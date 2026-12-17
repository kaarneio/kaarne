// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// Worktree create/remove wired into the launch flow, and the provisioning
// manifest — the fix for two real
// bugs: a worktree-per-task was ALWAYS created from master/main
// (a task started from any other branch/commit silently got none), and
// even a successful `git worktree add` only contains TRACKED files —
// `.mcp.json`, `.claude/settings.local.json`, CLAUDE.local.md, `.env`
// and friends are typically untracked/local-only, so an agent born into
// a bare worktree has no MCP tools, no hooks, no local instructions.
//
// Rules this module implements:
//   1. Worktree isolation is a launch-time toggle (ApiRoutes.cpp decides
//      whether to call create_worktree() at all) — this module has no
//      opinion on default-on/off.
//   2. Central location: one Kaarne-managed directory, not scattered
//      sibling directories next to each repo (central_worktrees_root()),
//      overridable via KAARNE_WORKTREES_ROOT so it can be surfaced in
//      settings later without this module changing.
//   3. Branch naming: `<prefix><name>`, `<name>` resolved by
//      resolve_worktree_name()'s precedence (explicit > work-item slug >
//      auto-generated). The prefix (Brand::kActiveBranchPrefix) is centralized in
//      worktree_branch_name() specifically so the future MCP-facing
//      `git` tool (a later task on this same plan) can reuse the exact
//      same convention instead of inventing a second one.
//   4. Provisioning reuses this repo's own install-wizard machinery
//      (KaarneInitMcpJson.hpp's write_mcp_json_stdio, KaarneInitHooks.hpp's
//      write_claude_settings_hooks) rather than a second, drifting
//      "which files does an agent need" implementation — see
//      Worktree.cpp's provisioning_manifest().
//
// The lifecycle, repo-identity and MCP `git` tool work builds ON this module rather than
// replacing anything above: `is_worktree_clean`/`worktree_disk_usage_bytes`
// below are the lifecycle work's own mechanical primitives — the
// RETENTION POLICY (when to actually call them) still lives at the call
// site (ApiRoutes.cpp), same division create/remove always had — and
// `list_worktrees` is the `git` tool's `worktree_list` action's own
// mechanism, added here so it shares this module's single `run_git`
// helper instead of a second `git worktree list` implementation. Repo-
// identity resolution (a worktree path -> which Storage repo_id it
// belongs to) is deliberately NOT added here even now: that lives in
// Storage/RepoStore.hpp, which calls Discovery::git_common_dir (a
// different primitive, in a different module) to answer it — this module
// only knows how to create/inspect/remove a worktree, never how Kaarne's
// own database identifies one.

#include "kaarne/Error.hpp"

#include <chrono>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace kaarne::Orchestrator
{
    // Resolves the `<name>` half of the `kaarne/<name>` branch (see
    // worktree_branch_name below) by this precedence: an
    // explicitly supplied name wins if non-empty; otherwise the work-item
    // slug the session was launched from, if any; otherwise a freshly
    // generated one. The result is sanitized to a safe git-ref-name AND
    // filesystem-directory-name component (it doubles as both — see
    // Worktree.cpp) — never returns a string that could produce an
    // invalid branch name or escape the intended directory.
    [[nodiscard]] std::string resolve_worktree_name(const std::string& explicit_name, const std::string& work_item_slug);

    // The one place a new branch gets its prefix (rule 3; Brand::
    // kActiveBranchPrefix) — never build a branch name any other
    // way, here or in a future caller.
    [[nodiscard]] std::string worktree_branch_name(const std::string& name);

    // A SHORT branch name under kaarne/, with
    // something after the prefix (any other name is not one -- this binary
    // does not manage it). NECESSARY for a reaper to act, never
    // sufficient: the reapers still need their own ownership/age/clean rules,
    // and no reaper deletes a branch at all (they remove the worktree and
    // verify the branch survived).
    [[nodiscard]] bool is_kaarne_branch(std::string_view branch);

    // The reaper's skip reason for a branch is_kaarne_branch refuses: "not a Kaarne branch".
    [[nodiscard]] std::string unmanaged_branch_reason(std::string_view branch);

    // Every local branch under kaarne/, sorted by refname (git's order),
    // whether or not a worktree or a record exists. Reads only.
    struct KaarneBranch
    {
        std::string name; // short: "kaarne/x"
        std::string sha;
    };
    [[nodiscard]] std::expected<std::vector<KaarneBranch>, Error> list_kaarne_branches(const std::filesystem::path& repo_root);

    // `~/.kaarne/worktrees` by default (HOME on POSIX, USERPROFILE on
    // Windows), or KAARNE_WORKTREES_ROOT verbatim when set, or a value
    // persisted via `kaarne --set-root worktrees <path>` — see
    // RootsConfig.hpp's own top-of-file
    // comment for the full env > config.json > default resolution order
    // this now delegates to (RootsConfig::resolve_root_with_source). What
    // tests use to avoid ever touching a real home directory.
    [[nodiscard]] std::filesystem::path central_worktrees_root();

    // Build dirs live in a central location (on a big disk),
    // configurable in Orchestrator settings next to the
    // worktree root. This is that settings row:
    // KAARNE_BUILD_ROOT verbatim when set, else a value persisted via
    // `kaarne --set-root build <path>` (RootsConfig.hpp), else
    // `<home>/.kaarne/build` (same HOME/USERPROFILE resolution as
    // central_worktrees_root/central_quick_chat_root above). See
    // RootsConfig.hpp's own top-of-file comment for why this exists: the
    // process that WRITES a preset referencing this value is not always
    // the process that later READS it back (CLion never inherits a
    // shell-only env var), so a value set once needs to be visible to
    // every process on the machine, not just the shell it was exported in.
    [[nodiscard]] std::filesystem::path build_root();

    // The ONE shared cache root every
    // worktree's generated CMakeUserPresets.json points sccache and
    // CPM_SOURCE_CACHE at (write_cmake_user_presets in Worktree.cpp).
    // Same seam shape as build_root() just above:
    // KAARNE_CACHE_ROOT verbatim when set (set at user level;
    // 20 GB cap, per device), else a value persisted via `kaarne --set-root
    // cache <path>` (RootsConfig.hpp), else `<home>/.kaarne/cache`.
    // Deliberately a SEPARATE root from build_root(): the build root is
    // per-repo/per-branch and gets reaped by the reap policy; the cache
    // root is never per-worktree and must outlive every individual build
    // dir the reaper clears — see ensure_worktree_build_link's own doc
    // comment for why the two must never be conflated (a reap sweep must
    // never touch this root's <root>/sccache or <root>/cpm subdirectories).
    [[nodiscard]] std::filesystem::path cache_root();

    // The shared secondary-cargo
    // target dir's own path (`build_root()/cargo-target-<repo-slug>`, a
    // SIBLING of `build_root()/<repo-slug>/`, never inside it — see
    // generate_kaarne_build_bat's own cargo branch comment in Worktree.cpp
    // for the full "why a sibling, why shared across worktrees" reasoning
    // this function's own naming mirrors). This directory outlives every
    // individual worktree's build dir and is NEVER swept by reap_worktrees
    // (only the build-root budget eviction deletes it automatically) —
    // exposed publicly so reap_worktrees' own census (an INFORMATIONAL
    // row: path, size, "never reaped automatically") and the
    // /api/agent-sessions/worktrees route (the board's cache line)
    // can both report on it from the SAME formula the generated launchers
    // themselves use, rather than a third hand-copy of "cargo-target-" +
    // some repo-slug derivation drifting out of sync with the other two.
    // Existence is the caller's own concern (std::filesystem::exists) —
    // this never touches disk, just computes the path a real one would
    // live at once any worktree of this repo has run `--system cargo`
    // once.
    [[nodiscard]] std::filesystem::path shared_cargo_target_dir(const std::filesystem::path& repo_root);

    // Public so BuildProfileDetector.cpp
    // can call the ONE real implementation instead of keeping its own copy
    // of the PATH-walk + documented winget/`~/.cargo/bin` fallback logic.
    // Resolves
    // sccache's ABSOLUTE path at call time so a generated preset/launcher
    // script never trusts a SPAWNED CHILD's own inherited PATH
    // (ProcessSupervisor.cpp's interrupt_helper_path() sets the identical
    // "never PATH, never the working directory" precedent). Tries the
    // calling process's own PATH first, then the documented fallback list
    // (winget's `%LOCALAPPDATA%\Microsoft\WinGet\Packages\<PackageId>*\
    // sccache-v*\sccache.exe` layout, then `~/.cargo/bin` for a `cargo
    // install sccache` setup). Returns std::nullopt, never an Error:
    // absence is an expected, honestly-degraded outcome ("never fail the
    // launch" — write_cmake_user_presets/BuildProfileDetector's own cache
    // defaults both consume std::nullopt by omitting the launcher, not by
    // failing).
    //
    // Checked FIRST, ahead of PATH/winget/
    // cargo, is `<cache_root>/bin/sccache.exe` — Kaarne's own fork with the
    // `/d1trimfile` MSVC-parser patch that makes cross-worktree sccache
    // hits possible at all (see the PROVENANCE.txt the installer,
    // packaging/windows/install-sccache-fork.ps1, writes beside it, for the
    // fork/build history). That file is named `sccache.exe`, deliberately
    // NOT a suffixed name:
    // sccache's own cmdline.rs compares
    // argv[0]'s file_stem against its literal CARGO_PKG_NAME ("sccache")
    // to decide whether it's been copied/symlinked under a compiler's own
    // name, and a binary with a suffixed name fails that
    // check on every invocation, sending it down the "impersonate a
    // compiler" branch — which for THIS binary means it tries to compile
    // using itself as the compiler, recursing without bound (visible with
    // SCCACHE_LOG=sccache=trace: `Command::Compile` with the
    // suffixed binary itself and ["--version"], spawning processes
    // within seconds). The rename alone fixes it
    // (byte-identical binary, `sccache.exe`, returns
    // instantly). write_cmake_user_presets() re-derives this same
    // `<cache_root>/bin/sccache.exe` path to decide whether the resolved
    // sccache IS Kaarne's fork (never by sniffing version output).
    [[nodiscard]] std::optional<std::filesystem::path> resolve_sccache_executable();

    // The one shared
    // definition of the three sccache env vars every spawn/generation site
    // in this file sets: SCCACHE_SERVER_PORT (resolved via
    // RootsConfig::resolve_sccache_server_port() -- env
    // KAARNE_SCCACHE_SERVER_PORT > config.json > "4227" default --
    // Worktree.cpp's own kaarne_sccache_server_port() helper), SCCACHE_DIR
    // (`<cache_root>/sccache`), and
    // SCCACHE_CACHE_SIZE (the 20G cap). Before this helper
    // existed, cache_stats() built its own two-entry env_overrides by hand
    // and silently dropped SCCACHE_CACHE_SIZE — harmless as long as some
    // OTHER call site (a generated preset/launcher) happened to spawn the
    // port-4227 server first, but the moment cache_stats() was the first
    // caller (e.g. the board polling before any build ran), the server
    // spawned with sccache's own 10 GiB default and kept it for its whole
    // lifetime, silently ignoring the 20G cap for as long as that server
    // stayed alive. `cache_root` is the SAME root every caller
    // already had on hand (`cache_root_dir` in write_cmake_user_presets,
    // `path_from_utf8(profile.cache.root)` in the generated launchers,
    // `cache_root_override.value_or(cache_root())` in cache_stats) — this
    // does not resolve it itself, only derives the triple from it. The
    // `dir` member is returned as an unformatted std::filesystem::path
    // deliberately: callers still apply their OWN path formatting
    // (generic_separators for the JSON preset and the POSIX launcher,
    // windows_path for the Windows launcher, utf8_string for cache_stats'
    // env_overrides) so this changes zero bytes of any existing
    // preset/launcher output. Exposed here (rather than kept file-private)
    // purely as a test seam — cache_stats_test.cpp asserts the spawned
    // triple directly instead of spawning a real sccache process.
    //
    // An optional 4th member,
    // `basedirs` — SCCACHE_BASEDIRS's own value, present only when the
    // caller passes at least one root via `basedir_roots` below. This is
    // NOT part of the always-set triple (Cargo callers and cache_stats()
    // omit `basedir_roots` and get `basedirs == std::nullopt`, so their
    // generated output is byte-for-byte unchanged) — only write_cmake_
    // user_presets() passes roots, and only when the resolved sccache is
    // Kaarne's own `/d1trimfile`-patched fork (stock sccache gets neither
    // the `/d1trimfile` flags nor BASEDIRS: BASEDIRS alone has no
    // effect on the __FILE__-content leak — so setting it without the flags
    // that make it useful would be pure noise).
    // Five more optional members,
    // populated only when RootsConfig::resolve_cache_backend() resolves
    // backend == S3 AND (unless overridden for a test) the endpoint
    // passes CacheBackendProbe's short reachability check. `used_s3_backend
    // == false` (the default — every existing caller/test, which never
    // configures the s3 backend, is byte-for-byte unaffected) means "use
    // the local disk cache only", the SAME degrade path a Local backend
    // always took. `fallback_reason` is set (and the condition already
    // logged to stderr by sccache_environment() itself) whenever backend
    // == S3 but `used_s3_backend` stayed false — an unreachable endpoint,
    // never a silent no-op.
    struct SccacheEnvironment
    {
        std::string server_port;   // SCCACHE_SERVER_PORT
        std::filesystem::path dir; // SCCACHE_DIR = <cache_root>/sccache (caller formats it) — the local fallback, ALWAYS set regardless of backend
        std::string cache_size;    // SCCACHE_CACHE_SIZE
        std::optional<std::string> basedirs; // SCCACHE_BASEDIRS, ';'-joined (Windows) -- caller formats each root

        bool used_s3_backend = false;
        std::optional<std::string> s3_bucket;     // SCCACHE_BUCKET
        std::optional<std::string> s3_endpoint;   // SCCACHE_ENDPOINT
        std::optional<std::string> s3_region;     // SCCACHE_REGION -- ALWAYS set when used_s3_backend, defaulting to "auto" (docs/S3.md: effectively required with a custom endpoint, not truly optional)
        std::optional<std::string> s3_key_prefix; // SCCACHE_S3_KEY_PREFIX
        std::optional<bool> s3_use_ssl;           // SCCACHE_S3_USE_SSL
        std::optional<std::string> fallback_reason;
    };
    // `basedir_roots`: absolute paths to register via
    // SCCACHE_BASEDIRS (docs/Configuration.md: "Multiple directories can
    // be separated by ';' on Windows hosts and by ':' on any other
    // operating system" — this codebase is MSVC/Windows-only for the
    // sccache path, so always ';'). Each root is formatted with
    // generic_separators() — sccache normalizes both the recorded
    // argument text and every basedir to forward-slash + lowercase before
    // comparing them (src/util.rs normalize_win_path), so the JOIN
    // separator is the only Windows-specific bit here, not the per-path
    // separator style. Empty (the default) means "no basedirs" and
    // `basedirs` comes back std::nullopt — existing callers (Cargo
    // launchers, cache_stats()) are unaffected.
    //
    // `s3_reachable_override`: std::nullopt (the default,
    // every real call site) runs the real network probe
    // (CacheBackendProbe::probe_s3_endpoint_reachable) when — and only
    // when — RootsConfig::resolve_cache_backend() resolves backend == S3.
    // A test that wants to exercise the s3 branch WITHOUT a network call
    // passes `true`/`false` directly, skipping the probe entirely — the
    // same "optional override seam for testability" shape cache_stats'
    // own `sccache_path_override`/`cache_root_override` already establish
    // in this file.
    [[nodiscard]] SccacheEnvironment sccache_environment(
        const std::filesystem::path& cache_root, const std::vector<std::filesystem::path>& basedir_roots = {},
        std::optional<bool> s3_reachable_override = std::nullopt);

    // The orchestrator board's "cache: X%
    // hits (h/m), size G of cap G" line, and the API's top-level `cache`
    // object it comes from. Every field is `std::optional`, not a bare
    // number: `sccache_available=false` (absent binary, spawn failure, a
    // non-zero exit, or unparseable output) means every other field stays
    // nullopt — a caller must never render "0%"/"0 of 0" for "we don't
    // know," per the "absent sccache → nulls, never an error"
    // rule. `hit_rate_percent` is separately nullopt even when
    // `sccache_available` is true, for the honest zero-requests case
    // (`hits+misses==0` — a fresh cache, or a server that only just
    // started) where any rate would be a fabricated number, not a real
    // 0%. ccache is NOT implemented (scope note: parsed
    // only if trivially symmetric with sccache's shape; it isn't --
    // ccache's `-s` output has no single "hit rate" line and a very
    // different stats vocabulary -- so this is sccache-only for v1).
    struct CacheStats
    {
        bool sccache_available = false;
        std::optional<std::uint64_t> hits;
        std::optional<std::uint64_t> misses;
        std::optional<double> hit_rate_percent;    // 0..100
        std::optional<std::uint64_t> cache_size_bytes;
        std::optional<std::uint64_t> max_cache_size_bytes;
    };

    // Pure parser, exposed for testing against fixture text without
    // spawning a real sccache process — `json_text` is exactly what
    // `sccache --show-stats --stats-format=json` writes to stdout (chosen
    // over the plain-text table format precisely because it's a stable,
    // machine-parseable shape rather than column-aligned label text: see
    // this function's own .cpp comment for the real field names observed
    // against sccache 0.17.0). Never throws: malformed/empty/unexpected-
    // shape input degrades to a default-constructed CacheStats{}
    // (sccache_available stays false) rather than propagating a parse
    // exception into a caller that's never allowed to fail this API.
    [[nodiscard]] CacheStats parse_sccache_stats_json(const std::string& json_text);

    // Runs `<sccache> --show-stats --stats-format=json` with
    // SCCACHE_SERVER_PORT/SCCACHE_DIR set to Kaarne's own values
    // (the resolved sccache server port --
    // RootsConfig::resolve_sccache_server_port() -- and
    // `<cache_root>/sccache` — the same two env
    // vars write_cmake_user_presets/write_build_launchers already bake
    // into every generated preset/launcher, so this asks the SAME server
    // a real build talks to, never a different one) and parses the
    // result. `sccache_path_override`/`cache_root_override` exist ONLY
    // for this function's own test (a real PATH-resolved sccache install
    // is not guaranteed on every machine this suite runs on) — a caller
    // in production code always omits both, which resolves via
    // resolve_sccache_executable()/cache_root() exactly like every other
    // sccache call site in this file. Absence of a resolvable/executable
    // sccache binary, a spawn failure, a non-zero exit, or a timeout all
    // degrade to the same CacheStats{} default (sccache_available=false)
    // — this function is never allowed to return an Error; the board/API
    // must always have SOMETHING to render. Spawns a real process (this
    // is the "slow IO" the API route wraps in
    // unlock_dispatch_for_slow_io — never call this while holding
    // dispatch_mutex_).
    [[nodiscard]] CacheStats cache_stats(
        std::optional<std::filesystem::path> sccache_path_override = std::nullopt,
        std::optional<std::filesystem::path> cache_root_override = std::nullopt);

    // sccache's SERVER process (not the
    // client) does all argument parsing and hashing, so whichever binary
    // first spawns the server on a given port wins for that server's
    // whole lifetime. Kaarne's port (env-overridable, default
    // 4227 -- RootsConfig::resolve_sccache_server_port()) must be
    // served by Kaarne's own `/d1trimfile`-patched fork (kaarne_sccache_
    // fork_path) — a stock server there silently makes every /d1trimfile
    // compile "non-cacheable (multiple input files)" (the root
    // cause there). Since the fork and a stock build can report the identical
    // CARGO_PKG_VERSION, identity is read from the "+kaarne" marker the
    // fork's own server.rs appends to its reported version (see the
    // fork's PROVENANCE.txt) — never from the numeric version alone.
    enum class SccacheServerIdentity
    {
        Fork,        // reported version carries the "+kaarne" marker
        NotFork,     // a well-formed response came back with no marker -- assume stock
        Unreachable, // spawn failed, timed out, non-zero exit, or unparseable JSON -- honest "don't know", never guessed as NotFork
    };

    // Pure parser, exposed for testing against fixture text without
    // spawning a real sccache process -- `json_text` is exactly what
    // `sccache --show-stats --stats-format=json` writes to stdout (the
    // top-level `"version"` field parse_sccache_stats_json above doesn't
    // read). Malformed/empty input or a missing/non-string `version` field
    // both return Unreachable, same "never guess" rule CacheStats' own
    // header comment documents.
    [[nodiscard]] SccacheServerIdentity parse_sccache_server_identity(const std::string& json_text);

    // The other half of a server's identity
    // that matters, read from the SAME `--show-stats --stats-
    // format=json` response identity above parses (server.rs's `ServerInfo.
    // basedirs`, always present as an array — possibly empty — never a
    // string like the plain-text "(none)" the human-readable table prints
    // for that case). `nullopt` on malformed/absent/non-array/non-string-
    // element input is an honest "don't know" — NOT the same thing as an
    // empty array, which is a real, meaningful answer ("no basedirs
    // configured", the exact root-cause signature) that must compare
    // as a mismatch against any non-empty expectation, not get silently
    // treated as "couldn't tell, assume fine".
    [[nodiscard]] std::optional<std::vector<std::string>> parse_sccache_server_basedirs(const std::string& json_text);

    // The comparison ensure_kaarne_sccache_server uses to
    // decide `basedirs_ok`. Mirrors just enough of sccache's own Config
    // normalization (src/util.rs normalize_win_path / Config::from_env_
    // and_file_configs) for a server-reported basedir and a Kaarne-
    // formatted expected root to compare equal regardless of case,
    // backslash-vs-forward-slash, or which one already carries the
    // trailing separator: lowercased, backslashes converted to forward
    // slashes, exactly one trailing `/`. Order-independent (set equality).
    // Exposed here (rather than kept file-private) purely as a test seam,
    // same rationale as the other pure parsers above -- driving
    // ensure_kaarne_sccache_server's "wrong basedirs" branch for real would
    // require a live sccache server, which this codebase's unit tier
    // deliberately never spawns (see cache_stats_test.cpp's own header
    // comment).
    [[nodiscard]] bool sccache_server_basedirs_match_expected(
        const std::vector<std::string>& actual, const std::vector<std::filesystem::path>& expected_roots);

    struct SccacheServerCheckResult
    {
        SccacheServerIdentity identity = SccacheServerIdentity::Unreachable;
        bool basedirs_ok = false; // only meaningful when identity == Fork; see ensure_kaarne_sccache_server
        bool stopped = false;     // true when a wrong/absent-config server was found and --stop-server was issued
        bool started = false;     // true when `<exe> --start-server` was issued and reported success
        bool refused_not_fork = false; // true when `exe` is not Kaarne's fork at <cache_root_dir>/bin/sccache.exe -- nothing spawned
    };

    // Queries the sccache server on `port` (via `exe`,
    // SCCACHE_SERVER_PORT pinned to `port` -- never Kaarne's own resolved
    // sccache server port implicitly, so this is safe to point at an
    // isolated test port) and
    // checks BOTH its identity (the "+kaarne" marker) and, when `exe` is the
    // fork, whether its reported `basedirs` match `basedir_roots` (each
    // formatted/compared the same normalized way sccache itself compares
    // basedirs -- case-insensitive, backslash/forward-slash-insensitive,
    // trailing-separator-insensitive). Anything other than "Fork with
    // matching basedirs" -- NotFork, Unreachable (nothing answered, e.g. a
    // port that's never been used), or Fork with wrong/missing basedirs --
    // stops whatever might be listening (best-effort; stopping a genuinely
    // absent server just fails harmlessly) and then issues `<exe>
    // --start-server` with the FULL correct env (SCCACHE_SERVER_PORT,
    // SCCACHE_DIR, SCCACHE_CACHE_SIZE, and SCCACHE_BASEDIRS built from
    // `basedir_roots`) so THIS call deterministically defines the server's
    // env for its whole lifetime, rather than leaving it to whichever
    // client happens to spawn one next (that "next client" was historically
    // cache_stats() itself, with no
    // basedirs at all).
    // `basedir_roots` empty reproduces the identity-
    // only behaviour except that an absent/wrong server is now actively
    // started (not just stopped and left for later). Never touches any
    // port other than `port`. Best-effort and non-fatal like every other
    // sccache call in this file: a spawn failure anywhere in this sequence
    // is logged, never propagated as an Error -- the caller always gets a
    // result, never a thrown/returned failure.
    //
    // HARD GUARD: does NOTHING --
    // no query, no --stop-server, no --start-server; `refused_not_fork`
    // set -- unless `exe` IS Kaarne's own fork at `<cache_root_dir>/bin/
    // sccache.exe` (the same identity provision_worktree already required
    // before calling this). A stock sccache can never "heal" the shared
    // server -- it can only replace the fork with a stock server. A gate
    // run that reaches this via cache_stats() with a stock binary (the
    // isolated test KAARNE_CACHE_ROOT has no fork) against the default
    // port 4227 would otherwise stop the REAL shared server.
    [[nodiscard]] SccacheServerCheckResult ensure_kaarne_sccache_server(
        const std::filesystem::path& exe, const std::string& port, const std::filesystem::path& cache_root_dir,
        const std::vector<std::filesystem::path>& basedir_roots = {});

    // Quick-chat (Ask-AI) sessions have no
    // repo picker, so they always send
    // `noRepo:true` and previously fell straight through
    // ApiRoutes.cpp's own no-repo fallback to the user's HOME directory.
    // `.mcp.json` is only ever written into a repo/worktree root
    // (KaarneInitMcpJson.hpp's write_mcp_json_stdio, called from
    // provision_worktree below, `kaarne-index --init`, or SetupWizard) —
    // HOME has none, so the spawned `claude` process never saw
    // `mcp__kaarne__*` tools at all. `~/.kaarne/quick-chat` by default (same
    // HOME/USERPROFILE resolution as central_worktrees_root above), or
    // KAARNE_QUICK_CHAT_ROOT verbatim when set (same test-isolation seam).
    [[nodiscard]] std::filesystem::path central_quick_chat_root();

    // Creates a fresh, uniquely named directory under
    // central_quick_chat_root() and writes a real stdio `.mcp.json` into
    // it (write_mcp_json_stdio — the SAME operator-trust stdio shape every
    // other spawned session already gets; the rule is explicit
    // parity with Implementer/Verifier sessions, not
    // a new scoped-token mechanism). No git checkout of any kind — a
    // quick-chat session is meant to be a lightweight, repo-agnostic quick
    // question, so this is deliberately just
    // a bare scratch directory with `.mcp.json` in it, not a worktree.
    //
    // `repo_root` (the same symptom as this function's own header --
    // also reused by ApiRoutes.cpp for the ordinary "no repo
    // chosen" launch path now, not just quick-chat) is threaded straight
    // into write_mcp_json_stdio's own `repo_root` param, so the spawned
    // session's KAARNE_REPO_ROOT resolves to the SAME database the caller
    // itself is running against instead of an isolated, near-empty one
    // sitting inside the scratch dir. Default "" preserves the exact
    // original quick-chat behavior (no KAARNE_REPO_ROOT written) for any
    // existing caller that doesn't pass one.
    // Returns the directory's path on success.
    // `daemon_url`/`daemon_token` — threaded
    // straight into write_daemon_sidecar (KaarneInitMcpJson.hpp) so a
    // quick-chat session gets the same daemon-reachability fix an
    // ordinary worktree launch does. Deliberately NEVER threaded into
    // write_mcp_json_stdio's own call just above — see write_daemon_
    // sidecar's own doc comment for
    // why the secret stays out of `.mcp.json` entirely. Both default to
    // "" ("nothing to hand down" — the pre-existing behavior for every
    // caller that has no daemon coordinates, e.g. running with no HTTP
    // dashboard at all).
    [[nodiscard]] std::expected<std::filesystem::path, Error> ensure_quick_chat_scratch_dir(
        const std::string& repo_root = "", const std::string& daemon_url = "", const std::string& daemon_token = "",
        const std::string& workspace = "", std::vector<std::string>* notices = nullptr);

    // Resolves
    // the PRIMARY repository root for `path_in_repo`, even when
    // `path_in_repo` is itself a LINKED worktree (or a subdirectory of
    // one), rather than trusting `path_in_repo`'s own last path
    // component. Every caller that turns a "working_dir" into a repo
    // identity for naming (repo_worktree_subdir_name, and therefore both
    // central_worktrees_root()/<slug> and central_build_dir_candidate's
    // own build_root()/<slug>) or for worktree-cap accounting
    // (list_running_worktrees_for_repo below) MUST resolve through this
    // FIRST: feeding it a launching session's own (possibly nested)
    // worktree path directly — Discovery::git_top_level(working_dir)'s
    // raw result — named/counted against a session-slug-shaped bucket
    // ("session-<id>") instead of the repo's own canonical one
    // ("kaarne"), landing a worker launched from a worktree-based
    // Overseer outside the build-dir reaper's sweep root and outside the cap's
    // own accounting for its sibling launches from a non-nested caller.
    // Internally the same `git rev-parse --path-format=absolute
    // --git-common-dir` primary-root resolution write_build_presets_for_
    // checkout's own is_linked_worktree branch already uses (see that
    // function's header comment) — idempotent for a main checkout
    // (its own --git-common-dir IS its own .git dir already). Falls back
    // to `path_in_repo` unchanged when it isn't inside a git working
    // tree at all (a scratch/no-repo directory) — the same fallback
    // every Discovery::git_top_level call site already relies on.
    [[nodiscard]] std::filesystem::path resolve_canonical_repo_root(const std::filesystem::path& path_in_repo);

    struct WorktreeRequest
    {
        std::filesystem::path repo_root; // the main checkout `git worktree add` is run against
        std::string explicit_name;       // highest naming precedence; "" = not given
        std::string work_item_slug;      // second precedence; "" = not given
        std::string ref;                 // branch/tag/commit to base the worktree on; "" = repo_root's current HEAD
    };

    struct WorktreeInfo
    {
        std::filesystem::path path; // absolute path under central_worktrees_root()
        std::string branch;         // worktree_branch_name(<name>)

        // The commit `branch` pointed
        // at the instant this worktree was created — captured via `git
        // rev-parse HEAD` inside the freshly created worktree itself,
        // right after `git worktree add` (see create_worktree), NOT by
        // re-resolving `request.ref` a second time. is_worktree_clean's
        // comparison point: "no unpushed/unmerged commits on its branch"
        // means no commits reachable from HEAD that weren't already
        // reachable from THIS commit. Empty when creation couldn't
        // resolve it (should not happen if `create_worktree` itself
        // succeeded, but a caller that got a WorktreeInfo some other way
        // — e.g. hand-built in a test — may leave it empty); treat empty
        // as "unknown," never as "clean."
        std::string base_commit;
    };

    // Creates a new worktree via `git worktree add -b <branch> <path>
    // <ref>` — `<ref>` defaults to `repo_root`'s own current HEAD when
    // `request.ref` is empty, NEVER a hardcoded `master`/`main` (that's
    // the exact bug this function exists to avoid: a task started from
    // any other branch silently got a worktree of the wrong code). Does
    // NOT provision the result — call provision_worktree separately, and
    // treat a provisioning failure as reason to remove_worktree what was
    // just created (see ApiRoutes.cpp's launch route for that sequence).
    [[nodiscard]] std::expected<WorktreeInfo, Error> create_worktree(const WorktreeRequest& request);

    // Removes a worktree via `git worktree remove --force`, falling back
    // to `git worktree prune` (to reconcile git's own administrative
    // state) if the directory is already gone for some other reason —
    // only a genuine failure (the worktree still listed afterward) is
    // reported as an Error. Mechanically correct removal is this function's
    // job; WHEN to call it (idle timeout, disk pressure, ...) is the
    // separate lifecycle/auto-cleanup policy's to own.
    //
    // `<worktree_path>/build` may be an NTFS
    // junction into a central build_root() location (provision_worktree's
    // own doc comment) rather than a real directory — unlinked here
    // FIRST, as a plain reparse-point removal (never a recursive delete,
    // never following it), before `git worktree remove` ever runs. Belt
    // and suspenders: MSVC's own std::filesystem::remove_all already
    // treats a directory junction as a symlink and refuses to recurse
    // into one (confirmed against the shipped STL), and git's own
    // recursive-delete has the same long-standing symlink-safety this
    // relies on too — but this removes the ambiguity outright rather
    // than leaning on either. A caller that already reaped build/ itself
    // (reap_one_worktree) finds nothing here to unlink — harmless no-op,
    // never a double-delete of real content either way, since this step
    // only ever touches the reparse point, never its target.
    //
    // Success means the
    // folder is GONE. A folder another process holds open (its current
    // directory: worktree_folder_in_use) is refused before anything is
    // touched; a folder still there after git ran (git deletes what it can,
    // fails on the folder, still drops the admin dir, so the prune above
    // finds nothing registered) is an Error too. Both carry the reason
    // "folder still exists: in use? ..." and write one server.log line.
    [[nodiscard]] std::expected<void, Error> remove_worktree(const std::filesystem::path& repo_root, const std::filesystem::path& worktree_path);

    // The up-front check
    // remove_worktree (and the removal paths of reap_one_worktree and the
    // session-age pass, before they unlink a build junction) run. Windows:
    // the folder itself is held open by another handle without
    // FILE_SHARE_DELETE -- what a process's current directory does, and why
    // git can empty the folder but never delete it -- seen on 5 tries ~100 ms
    // apart (a passing scanner handle is not a hold). Returns the reason
    // ("folder still exists: in use? <path> is held open by another process
    // (e.g. as its current directory) -- nothing removed"), or nullopt when it
    // is free, missing or cannot be told (access denied, ...: the after-git
    // check in remove_worktree is the backstop). A process whose cwd is a
    // SUBfolder is not seen here, only by that backstop. POSIX: always nullopt.
    [[nodiscard]] std::optional<std::string> worktree_folder_in_use(const std::filesystem::path& worktree_path);

    // The provisioning manifest (rule 4): for each known
    // untracked-but-necessary relative path, if it's ALREADY present in
    // the freshly created worktree (i.e. it was tracked at the checked-
    // out ref — never overwritten), does nothing; otherwise copies the
    // file verbatim from `repo_root` if it exists there, or regenerates
    // it via the install wizard's own writer if one exists for that
    // path; otherwise honestly skips it (nothing to reuse, and inventing
    // content — e.g. a `.env` secret — would be wrong). See
    // Worktree.cpp's provisioning_manifest() for the exact file list.
    // `daemon_url`/`daemon_token` — same
    // "nothing to hand down" default "" as ensure_quick_chat_scratch_dir
    // above; when non-empty, written ONLY to a `daemon.json` sidecar file
    // (KaarneInitMcpJson.hpp's write_daemon_sidecar) so a nested kaarne.exe
    // that doesn't see KAARNE_DAEMON_URL/TOKEN in its own process
    // environment has an inheritance-independent place to read them from.
    // Never threaded into the `.mcp.json` provisioning entry itself — see
    // write_daemon_sidecar's own doc comment for
    // why the secret stays out of that file entirely.
    //
    // Two more steps, always run, neither
    // part of the manifest's copy-or-generate-or-skip dance (same
    // reasoning as the daemon sidecar just above — this is Kaarne-
    // synthesized infrastructure, not a repo file to preserve/regenerate
    // in place): (1) ensures `worktree_build_dir(worktree_path)`'s central
    // directory exists, then links `<worktree_path>/build` to it via an
    // NTFS junction (no admin/Developer-Mode privilege needed, unlike a
    // symlink) — or, off Windows, a plain symlink — UNLESS something
    // already sits at `<worktree_path>/build` (never clobbers a real
    // directory or a link to its central dir; a link to another place is
    // re-pointed, see BuildLinkHealStatus); (2) writes a generated
    // `CMakeUserPresets.json` with `binaryDir` pointed at that same
    // central directory, for any tool that drives CMake via `--preset`
    // instead of `-B build`. Both are excluded from `is_worktree_clean`
    // the same way `build/` already is: `CMakeUserPresets.json` is added
    // to the repo's own SHARED `.git/info/exclude` (never staged, and —
    // being `info/exclude`, not a per-worktree file — one entry there
    // covers every worktree of this repo); `build/` doesn't need a
    // separate entry because this repo's own tracked `.gitignore` already
    // covers it, and is_worktree_clean's own build-dir pathspec exclusion
    // (Worktree.cpp) covers a foreign repo that doesn't. A failure in
    // either step is reported the same way a manifest-entry failure is —
    // joined into this function's own aggregate error — but never
    // prevents the OTHER provisioning steps from running.
    // `daemon_repo_root`
    // ("orchestrator(report) fails 'no session <id>' for Overseer-launched
    // worktree children on a foreign/unregistered repo") — when non-empty,
    // THIS is what gets baked into the new worktree's `.mcp.json` as
    // KAARNE_REPO_ROOT, never `repo_root` above. `repo_root` keeps its
    // existing, unrelated job: the origin checkout the provisioning
    // manifest copies untracked files FROM (`.claude/settings.local.json`
    // and friends) — that origin may be a repo Kaarne's own daemon has
    // never registered at all, and copying files from it is still
    // correct; baking ITS path into KAARNE_REPO_ROOT is not. Conflating
    // the two is exactly the bug this parameter exists to stop: pre-fix,
    // every worktree child's KAARNE_REPO_ROOT was `repo_root` itself
    // (Discovery::git_top_level of whatever working_dir the launch
    // started from) — correct by coincidence for a worktree of an
    // already-registered repo (its git top-level happens to trace back to
    // the daemon's own anchor), provably wrong for a working_dir Kaarne
    // has never seen before (a freshly cloned foreign repo): the spawned
    // child opened a brand-new, empty database inside that foreign clone
    // (`resolve_database_path`, ProjectRoot.cpp) instead of the real
    // shared one, and every `mcp__kaarne__orchestrator(report)` call from
    // it failed with "no session <id>" forever after (SessionReportStore
    // ::create_session_report's own SELECT, run against that isolated
    // db, never finding the row the ACTUAL daemon inserted into its own).
    // Same "keep the caller's DB" idea ensure_quick_chat_scratch_dir's own
    // `repo_root` parameter already applies for quick-chat/no-repo
    // launches (this file's own header comment on it) — reused here
    // rather than invented a second time. Default "" preserves this
    // function's exact prior behavior (repo_root wins) for every existing
    // caller that has no daemon coordinates to propagate (a direct-
    // handler test, or a bare single-process kaarne.exe with no daemon at
    // all) — see ToolsOrchestrator.cpp's own launch handler for the real
    // caller, which resolves this via ProjectRoot.hpp's own
    // own_repo_root_env against THIS process's environment (the identical
    // chain Server::create used to open ITS OWN database), never a fresh
    // git_top_level discovery.
    [[nodiscard]] std::expected<void, Error> provision_worktree(
        const std::filesystem::path& repo_root, const std::filesystem::path& worktree_path, const std::string& daemon_url = "",
        const std::string& daemon_token = "", const std::string& daemon_repo_root = "", std::vector<std::string>* notices = nullptr);

    // CODEX-RULES-PACKAGED: `notices` (both this function and ensure_quick_chat_scratch_dir; nullptr = nobody listens) receives
    // one line, describe_codex_rules(), for the Codex guard rules file written into `<dir>/.codex/rules/` beside the
    // Codex project config -- written | unchanged | source missing | not written. The line is information, never a
    // failure: a missing package source or an unwritable rules file does not fail provisioning or the launch (the launch
    // routes surface the line as a launch warning, so it is never silent).

    // The sentence that refuses a launch, resume or build in `checkout`, or
    // nullopt. This build writes hook entries that name the kaarne-* hook files only (KaarneInitHooks.cpp), so a
    // session in a checkout from before the hook rename would run without its guards. Refused: a LINKED worktree
    // (`.git` is a file) whose packaging/hooks holds the same hook under another brand prefix (a file ending in
    // "-guard-git.sh", "-guard-kill.sh" or "-report-denial.sh") and lacks the kaarne-* one -- "<checkout> lacks
    // packaging/hooks/kaarne-guard-git.sh (it holds <that file>): rebase or re-create this worktree". Honest skips,
    // never refused: a primary checkout (`.git` is a directory), a directory that is no git checkout, a foreign repo
    // (no packaging/hooks) and a ref from before the hooks existed (no hook file under any name). Filesystem stats
    // only; no lock is taken. Callers: provision_worktree (first step, before any settings file is written) and
    // AgentSessionRegistry::start/restart (before any spawn).
    [[nodiscard]] std::optional<std::string> refuse_checkout_without_hook_files(const std::filesystem::path& checkout);

    // The sentence that refuses a build in `checkout`, or nullopt. This
    // build writes CMakeUserPresets.json with the kaarne-central-build family only (-zi, -release), so a checkout whose
    // .kaarne/build.json still names that family under an older prefix (a `--preset <name>` / `--preset=<name>` in any
    // `configure` string ending in "-central-build", "-central-build-zi" or "-central-build-release") would fail its
    // configure with "no such preset". Refused with: "<checkout> lacks a .kaarne/build.json that names the
    // kaarne-central-build preset (it holds .kaarne/build.json naming <name>, a preset this build no longer writes):
    // rebase or re-create this worktree". Honest skips, never refused: a primary checkout (`.git` is a directory), no
    // git checkout, no profile, a profile that does not parse, any other preset name. Reads one file; no lock, no git.
    // Caller: the build tool, for configure/build/all, before the job row exists.
    [[nodiscard]] std::optional<std::string> refuse_checkout_with_old_preset(const std::filesystem::path& checkout);

    // The
    // failure this exists to catch: a `git -C
    // <worktree> config core.fsmonitor …` call, missing its `--worktree`
    // flag, silently lands in the PRIMARY checkout's shared `.git/config`
    // (every worktree of that repo reads the same file) and nothing
    // notices. `entries` is `git config --list
    // --show-origin`'s own key set, keyed by the bare key name (e.g.
    // "core.fsmonitor"), each mapped to a combined hash of every
    // `(origin file, value)` pair recorded under that key — the origin
    // file is folded into the hash specifically so a value that moves
    // from the repo's own `.git/config` to (say) an included file, or
    // vice versa, still counts as a change even if the value text itself
    // is unchanged. Deliberately never stores the raw value: some config
    // values are credential-shaped (a stored credential helper, an
    // embedded token) and this detector has no business persisting or
    // later logging one — a hash is enough to know THAT something under
    // a key changed, never WHAT it changed to.
    struct GitConfigSnapshot
    {
        std::map<std::string, std::size_t> entries;
    };

    // Runs `git -C repo_root config --list --show-origin` and parses it
    // into a GitConfigSnapshot. Best-effort: a spawn/timeout/non-zero-exit
    // failure returns std::nullopt rather than an Error — every caller of
    // this (record_git_config_baseline, check_git_config_drift below)
    // treats "could not read git config this time" as "nothing to report
    // yet," never as a reason to fail whatever else it's doing (worktree
    // provisioning, a background drain tick).
    [[nodiscard]] std::optional<GitConfigSnapshot> read_git_config_snapshot(const std::filesystem::path& repo_root);

    // Called once, at provisioning time (provision_worktree), for
    // `repo_root` — always the PRIMARY checkout a worktree was created
    // from, never the worktree itself (a worktree has no `.git/config` of
    // its own to snapshot unless `extensions.worktreeConfig` is set for
    // it, and even then the shared file is still what this detector
    // cares about). Records repo_root's current git config as the
    // baseline check_git_config_drift below diffs future re-reads
    // against, in an in-process map keyed by repo_root's own normalized
    // path (see Worktree.cpp) — reachable from the background drain tick
    // via check_git_config_drift without either side touching Storage
    // (this detector's whole job is comparing two `git config` reads, not
    // persisting them past this process's own lifetime). A read failure
    // here is silently swallowed (see read_git_config_snapshot's own
    // comment) — this must never be able to fail a worktree launch.
    void record_git_config_baseline(const std::filesystem::path& repo_root);

    // The background drain tick's own half: re-reads repo_root's current
    // git config and diffs it against whatever record_git_config_baseline
    // (or a PRIOR check_git_config_drift call) last recorded for it,
    // returning the sorted, de-duplicated list of keys that were added,
    // removed, or changed hash since — empty when nothing changed. Always
    // updates the stored baseline to this read's own result before
    // returning (whether or not anything changed), so a given drift is
    // reported exactly once, on the tick it's first observed, never again
    // on every subsequent tick. A repo_root this process has no recorded
    // baseline for yet (nothing has called record_git_config_baseline
    // since this process started — e.g. the daemon restarted after a
    // worktree was already provisioned) silently SEEDS one from this very
    // read instead of reporting every pre-existing key as "new drift" —
    // there is no prior snapshot to have caught a real change against.
    // Returns an empty result (never reports anything) when the read
    // itself fails, same best-effort stance as read_git_config_snapshot.
    //
    // The read is skipped -- no git spawn,
    // an empty result -- while every config FILE the last read depended on
    // (the repo's shared `<common dir>/config` and `config.worktree`, the
    // user's global config: HOME/USERPROFILE `.gitconfig`, XDG `git/config`)
    // has the same (exists, mtime, size) as at that read AND that read is
    // younger than kGitConfigWatchMaxStampAge. A change outside those files
    // (system config, an `include.path` target) is therefore seen at the
    // latest kGitConfigWatchMaxStampAge later. `check` (optional) says
    // whether this call spawned git or was skipped as unchanged.
    inline constexpr std::chrono::seconds kGitConfigWatchMaxStampAge{600};
    struct GitConfigDriftCheck
    {
        bool spawned = false;   // a `git config --list` read ran
        bool unchanged = false; // skipped: same config-file stamps as the last read
    };
    [[nodiscard]] std::vector<std::string> check_git_config_drift(
        const std::filesystem::path& repo_root, GitConfigDriftCheck* check = nullptr);
    void clear_git_config_watch_state(); // tests: forget every baseline and stamp

    // The repository's COMMON git dir
    // (the `.git` every linked worktree and every subdirectory of the repo
    // shares), found the way git itself discovers it but on the filesystem
    // only, never spawning git: the nearest `.git` at or above `path`; a
    // `gitdir:` file is followed, then that git dir's `commondir` pointer.
    // Lexically normalized; empty when no `.git` is found or it cannot be
    // read. Identity for de-duplication (normalize_for_join of it), never a
    // path handed to git.
    [[nodiscard]] std::filesystem::path git_common_dir_of(const std::filesystem::path& path);

    // One repo root per REPOSITORY:
    // `repo_roots` (registrations, in order) grouped by git_common_dir_of;
    // each group is represented by the registration that IS the primary
    // checkout (the common dir's parent, when the common dir is a `.git`)
    // if one is registered, else by the group's first registration. A root
    // whose common dir cannot be found is its own group. First-appearance
    // order; exact duplicates collapse too.
    [[nodiscard]] std::vector<std::filesystem::path> unique_repo_roots_by_common_dir(const std::vector<std::filesystem::path>& repo_roots);

    // The repo roots a reap pass (the daemon's sweep and session-age ticks,
    // `kaarne --reap-worktrees` without --repo) runs over: one per git
    // REPOSITORY, at its top-level. Every registered local_root is resolved
    // with `git rev-parse --show-toplevel --git-common-dir` (one spawn per
    // root); a root that is not a git work tree, or is a subdirectory of
    // one (an indexed module repo such as src/kaarne, a vault folder inside
    // another repo), is skipped, never swept under its own leaf name. The
    // rest are de-duplicated by git common dir: the primary checkout (the
    // common dir's parent) wins when registered, else the first. Order is
    // registration order. `reason` reads after "repo=<root> skipped: ".
    struct ReapRepoRootSkip
    {
        std::filesystem::path root;
        std::string reason; // "not a git top-level (top-level <x>)", "not a git repository (...)", "same repository as <r> (...)"
    };
    struct ReapRepoRootSelection
    {
        std::vector<std::filesystem::path> roots;
        std::vector<ReapRepoRootSkip> skipped;
    };
    [[nodiscard]] ReapRepoRootSelection select_reap_repo_roots(const std::vector<std::filesystem::path>& registered);
    // "repo=<root> skipped: <reason>" -- the one log/CLI line per skipped root.
    [[nodiscard]] std::string format_reap_repo_root_skip(const ReapRepoRootSkip& skip);

    // resolve_canonical_repo_root (and
    // every other internal user of the same `git rev-parse --git-common-dir`
    // resolution) caches a SUCCESSFUL answer per path for this long; a hit
    // is only served while the `.git` entry governing the path is still the
    // same file/dir with the same mtime (a removed/recreated worktree or a
    // fresh `git init` is a miss). Failures are never cached.
    inline constexpr std::chrono::seconds kMainRepoRootCacheTtl{120};
    void clear_main_repo_root_cache(); // tests

    // GATE INTEGRITY FIX — provision_worktree
    // above only ever regenerates `<worktree_path>/CMakeUserPresets.json`
    // ONCE, at worktree creation. A worktree that already existed before a
    // fix to write_cmake_user_presets' generated content landed (the /
    // d1trimfile worktree-unique-token fix that motivated this function,
    // Worktree.cpp's own "GATE INTEGRITY FIX" comment) keeps whatever
    // stale preset it was born with forever — nothing ever calls
    // provision_worktree again for an existing worktree. This is the
    // self-heal entry point a launch/resume path should call right before
    // spawning a process into a worktree that might already exist:
    // idempotent (compares the freshly-generated content against what's
    // already on disk, returns `false`/no write when they already match,
    // leaving the file's mtime untouched — Worktree.cpp's own test
    // proves a second call back-to-back is a true no-op) and cheap (pure
    // in-memory JSON construction plus one file read/compare, no
    // subprocess). Returns `true` when the file was actually rewritten.
    //
    // GATE INTEGRITY FIX: the claim this
    // comment used to make here — "CMake will pick up the changed cache-
    // seeding flags on the NEXT --preset configure automatically" — is
    // only true for a build dir that has NEVER been configured before.
    // CMake's own Windows-MSVC platform module seeds the REAL
    // `CMAKE_CXX_FLAGS`/`CMAKE_C_FLAGS` cache variable from `_INIT` via a
    // plain `set(... CACHE STRING ...)`, no FORCE — a silent no-op once
    // that cache entry already exists from an earlier configure, which is
    // exactly the case an already-provisioned worktree hits every time.
    // Proved live: this very worktree's own build dir kept a stale,
    // shared-empty `/d1trimfile` replacement in `CMAKE_CXX_FLAGS` (and in
    // build.ninja's compile rules) long after its `CMakeUserPresets.json`
    // was correctly refreshed. A rewrite that changes the content now
    // also strips the stale `CMAKE_CXX_FLAGS`/`CMAKE_C_FLAGS` cache
    // entries straight out of the build dir's own CMakeCache.txt (see
    // Worktree.cpp's own `drop_stale_compiler_flags_cache_entries`), so
    // the NEXT `--preset` configure genuinely re-seeds both from the
    // freshly-rewritten `_INIT` value instead of leaving them frozen.
    // `repo_root` is accepted for signature symmetry with
    // provision_worktree but not currently read; see Worktree.cpp's own
    // definition for why `worktree_path` alone is sufficient today.
    //
    // Safety guard: the VERY FIRST thing this
    // function does is a positive linked-worktree test on `worktree_path`
    // — its `.git` must be a regular FILE whose content starts with
    // `gitdir:` (never true for a primary checkout, whose `.git` is a
    // directory), AND its canonical path must resolve under the
    // configured worktrees root (RootsConfig's own resolved root,
    // central_worktrees_root() — the same root create_worktree always
    // provisions under). Either check failing is a plain no-op — nothing
    // under `worktree_path` is opened, read, or written. This closes a
    // real safety gap at the four call sites: a session
    // launched WITHOUT `worktree:true` has `working_dir` = the caller's
    // own working directory, which for an ordinary launch from the
    // primary checkout could be the operator's real repo root — before
    // this check, this function would have happily rewritten ITS
    // CMakeUserPresets.json and stripped cache entries out of ITS real
    // build/CMakeCache.txt (worktree_build_dir honors an existing plain
    // `build` directory as-is). See `is_kaarne_provisioned_linked_worktree`
    // just below for the full reasoning.
    //
    // After that check passes, this
    // also re-syncs the worktree's untracked `.claude/settings.json` from
    // its PRIMARY checkout (resolved from `worktree_path` itself, never from
    // `repo_root`) when the bytes differ — the only hook every launch/
    // resume/respawn into an existing worktree passes through. Silent when
    // identical. A READ-ONLY worktree copy gets its
    // read-only bit cleared and the replace retried once (the source is
    // never touched); a refresh that still fails keeps the existing copy and
    // is REPORTED: after the presets are refreshed as usual, the function
    // returns an Error whose message starts "refresh_worktree_presets:
    // WARNING" (every caller logs it to the daemon's lifecycle/tools log and
    // never fails the launch on it). With no such warning the value still
    // reports the presets only.
    [[nodiscard]] std::expected<bool, Error> refresh_worktree_presets(
        const std::filesystem::path& worktree_path, const std::filesystem::path& repo_root);

    // Exported with external
    // linkage (it was internal-linkage only, local to
    // Worktree.cpp) so HttpServer.cpp's boot-time daemon-sidecar backfill can
    // reuse the SAME positive check refresh_worktree_presets above already
    // requires before touching anything under a worktree path, rather than
    // duplicating it: `worktree_path/.git` must be a regular FILE whose
    // content starts with "gitdir:" (never true for a primary checkout,
    // whose `.git` is a directory — a plain repo root must never match
    // this), AND the canonical path must resolve strictly under
    // central_worktrees_root() (resolves_under above) — the same root
    // create_worktree itself always provisions under. Either check
    // failing returns false; no filesystem write of any kind happens as a
    // side effect of calling this — it only ever opens `.git` to read its
    // first line. No behavior change from the pre-export version.
    [[nodiscard]] bool is_kaarne_provisioned_linked_worktree(const std::filesystem::path& worktree_path);

    // The gap: provision_
    // worktree's own preset/launcher writers (above) only ever run inside
    // an orchestrator-created worktree under central_worktrees_root(), so
    // the PRIMARY checkout (wherever an operator's IDE actually opens the
    // project — never a worktree) never gets a
    // CMakeUserPresets.json or a kaarne-build.bat/.sh at all: no shared
    // compiler cache, no central build dir, no launcher, for the one
    // checkout a developer actually builds from day to day. This is that
    // gap's fix — the SAME two writers (write_cmake_user_presets,
    // write_build_launchers) and the SAME info/exclude registration
    // provision_worktree already uses, wrapped behind one entry point so
    // `kaarne --write-build-presets` (AdminCli.cpp) and Server::create's own
    // daemon-startup hook (Mcp/Server.cpp) both call the identical,
    // single implementation rather than each re-deriving the sequence.
    //
    // Central build dir naming: `build_root() / repo_dir_name / slug`
    // (repo_dir_name = repo_worktree_subdir_name(repo_root), the same
    // sanitized repo-directory-name provisioning's own central_build_dir_
    // candidate uses) — e.g. `<build_root>\kaarne\kaarne-main`. `slug`
    // defaults to `<repo_dir_name>-main` when empty (the "main"/primary-
    // checkout counterpart to a worktree's own branch-slug), so calling
    // this repeatedly against the SAME checkout always resolves the SAME
    // binaryDir — never a fresh directory per call. An explicit non-empty
    // `slug` overrides that default, e.g. for a caller that wants a
    // dedicated central build dir separate from `-main` for some reason.
    //
    // Resolves the checkout's BuildProfile itself (kaarne::Build::
    // resolve_build_profile, no Storage::Database handle required — same
    // DB-independent resolution provision_worktree's own launcher step
    // already relies on) and refuses to write anything at all when
    // `system == BuildSystem::None` (Error::code == 2, the exact value
    // AdminCli.cpp's `kaarne --write-build-presets` maps to its own exit 2
    // — "no detectable build system" is a distinct, expected outcome, not
    // a generic failure). Every other failure (a write error, a resolve_
    // build_profile that throws, an info/exclude registration failure)
    // returns Error::code == 0, same convention every OTHER Error in this
    // file already follows.
    //
    // Idempotent by construction: write_cmake_user_presets/write_build_
    // launchers always truncate-and-rewrite (never "already exists, skip"
    // — see provision_worktree's own header comment on why: this is pure
    // Kaarne-synthesized infrastructure, never a repo file to preserve),
    // and ensure_info_exclude_pattern is a no-op once its line is already
    // present — calling this twice against the same repo_root produces
    // byte-identical output and never grows a duplicate info/exclude
    // entry. Never stages anything and never runs a git command that
    // touches the index — the only git invocation anywhere in this call
    // chain is `git rev-parse --git-path info/exclude` (read-only).
    //
    // Guards against running this against a
    // LINKED worktree (`<repo_root>/.git` a FILE,
    // not a directory), which would fall straight into repo_worktree_subdir_
    // name(repo_root)'s own "no usable filename()" fallback for a path
    // like "." (never resolved to absolute before reaching here), landing
    // on the generic "repo" and clobbering the worktree's own, already-
    // provisioned CMakeUserPresets.json with a bogus binaryDir. So it is
    // refused by default — `repo_root` is a linked worktree (`.git` a
    // FILE) or resolves under central_worktrees_root() — returning
    // Error::code == 2 (same "write nothing, exit 2" signal the "no
    // detectable build system" case already uses) with a one-line message
    // naming the main checkout to run this against instead. `allow_
    // worktree` (default false, preserves every existing caller's exact
    // prior behavior byte-for-byte — see AdminCli.cpp's own `--allow-
    // worktree` flag, the only thing that ever passes true) lifts the
    // refusal for a linked worktree that does NOT resolve under central_
    // worktrees_root() — an orchestrator-provisioned worktree is never
    // overridable, `allow_worktree` or not, since provisioning already
    // owns its presets. When lifted, the repo-directory-name half of the
    // naming is derived from the MAIN repository (`git rev-parse --git-
    // common-dir`'s parent, falling back to `git worktree list
    // --porcelain`'s first entry) instead of the worktree's own path, so
    // this resolves to the real repo name (e.g. "kaarne") rather than
    // whatever repo_worktree_subdir_name(repo_root) would've guessed.
    struct BuildPresetsResult
    {
        std::filesystem::path presets_path;      // <repo_root>/CMakeUserPresets.json
        std::filesystem::path launcher_bat_path; // <repo_root>/kaarne-build.bat
        std::filesystem::path launcher_sh_path;  // <repo_root>/kaarne-build.sh
        std::filesystem::path central_build_dir; // the resolved binaryDir both presets point at
    };
    [[nodiscard]] std::expected<BuildPresetsResult, Error> write_build_presets_for_checkout(
        const std::filesystem::path& repo_root, const std::string& slug = "", bool allow_worktree = false);

    // `kaarne --write-build-launchers [--check] <worktree>`. The launchers of
    // a Kaarne worktree are rendered at provision time by whichever binary
    // provisioned it, and re-rendered by the build tool only when one is
    // missing or .kaarne/build.json or a root changed (check_worktree_launcher_profile
    // below), so a template change alone reaches an existing worktree only
    // through this. Renders kaarne-build.bat/.sh from THIS binary's template
    // exactly as provision_worktree does (resolve_build_profile(worktree) +
    // worktree_build_dir(worktree), or where the heal will re-point a stale
    // build link), compares them byte-for-byte with the
    // files on disk, and -- unless `check_only` -- rewrites whichever
    // differs (plus the same info/exclude entries provision writes). Touches
    // nothing else: no CMakeUserPresets.json, no build/ junction, no cache.
    // Refuses (Error::code 2) anything that is not a Kaarne-provisioned
    // linked worktree (is_kaarne_provisioned_linked_worktree).
    struct WorktreeLauncherRender
    {
        std::filesystem::path bat_path;
        std::filesystem::path sh_path;
        bool bat_was_current = false; // the on-disk .bat already equalled this binary's template
        bool sh_was_current = false;
        bool written = false; // at least one file was rewritten (never with check_only)
    };
    [[nodiscard]] std::expected<WorktreeLauncherRender, Error> write_worktree_build_launchers(
        const std::filesystem::path& worktree_path, bool check_only);

    // Read-only: do this worktree's
    // kaarne-build.bat/.sh still record the fingerprint of its current
    // .kaarne/build.json and of the three roots (build, cache, worktrees; the
    // launchers carry them as literal text)? The build tool asks right before it records a job's
    // canary baseline and regenerates a Stale pair with
    // write_worktree_build_launchers.
    //  * Current: both launchers record the current fingerprint.
    //  * Stale: one differs, records none, or is missing. `recorded` and
    //    `current` carry the values for the job log.
    //  * NotEligible: not a Kaarne-provisioned linked worktree (so never the
    //    primary checkout), no launcher at all, or a launcher without the
    //    generated marker (hand-written, never overwritten).
    //  * ProfileInvalid: they differ but build.json does not parse; rendering
    //    from it would silently use the detected default instead.
    struct LauncherProfileCheck
    {
        enum class State
        {
            NotEligible,
            Current,
            Stale,
            ProfileInvalid,
        };
        State state = State::NotEligible;
        std::string recorded;
        std::string current;
    };
    [[nodiscard]] LauncherProfileCheck check_worktree_launcher_profile(const std::filesystem::path& worktree_path);

    // The "no changes" half of the
    // auto-clean policy: `git status --porcelain` in `worktree_path`
    // must be EMPTY (no uncommitted changes, no untracked files —
    // deliberately not scoped to tracked files
    // only) AND `base_commit` must be an ancestor of (or equal to) the
    // worktree's own current HEAD, i.e. no commits made in this worktree
    // that aren't already reachable from `base_commit` (`git rev-list
    // <base_commit>..HEAD --count` == 0). One deliberate carve-out:
    // the provisioning manifest's own
    // paths (.mcp.json and friends — provisioning_manifest() in
    // Worktree.cpp, provision_worktree's own list) are excluded from the
    // status check, since they're untracked-by-design infrastructure
    // Kaarne itself planted at creation time, not agent work — without
    // this carve-out EVERY freshly provisioned worktree would look dirty
    // from its very first moment and the "removed on session end"
    // half would never fire for anything. Errs toward false (NOT clean)
    // whenever either git call fails, `worktree_path` isn't a real
    // worktree anymore, or `base_commit` is empty ("unknown") — a false
    // negative here just means a worktree that's actually safe to remove
    // gets listed for a human to confirm instead; a false positive would
    // be silent data loss, which this function must never produce.
    [[nodiscard]] std::expected<bool, Error> is_worktree_clean(const std::filesystem::path& worktree_path, const std::string& base_commit);

    // ======================================================================
    // GET
    // /api/agent-sessions/worktrees must not spawn is_worktree_clean's two
    // git processes for EVERY tracked worktree on EVERY dashboard poll
    // (two CreateProcess per registration per poll, logged as
    // `agent-process spawn ... session=unknown` storms). Everything below is display-path only:
    // every DELETE decision (reap_one_worktree, the reapers, the git tool)
    // keeps calling the uncached is_worktree_clean above.
    // ======================================================================

    // Labels every run_git spawn made on the CURRENT thread while alive
    // (AgentProcess::spawn's session_id_for_log -- the `session=` field of
    // server.log's spawn/exit lines and the `run_git timeout` line), so a
    // storm names its caller instead of "unknown". Nests; restores the
    // previous label on destruction. With no label active, run_git logs
    // "run_git".
    // With no label active, run_git now
    // logs "run_git:<subcommand>" ("run_git:config", "run_git:rev-parse",
    // ...) -- the first argument that is not a global option.
    class ScopedGitLogLabel
    {
    public:
        explicit ScopedGitLogLabel(std::string label);
        ~ScopedGitLogLabel();
        ScopedGitLogLabel(const ScopedGitLogLabel&) = delete;
        ScopedGitLogLabel& operator=(const ScopedGitLogLabel&) = delete;

    private:
        // The label lives here; the thread-local run_git reads only points
        // at the innermost live one, so it has no destructor (Worktree.cpp says why that matters).
        std::string label_;
        const std::string* previous_ = nullptr;
    };

    // The run_git spawn census, process-
    // wide: label key (the label up to its first space, so
    // "context-rotation <session>" counts as "context-rotation") -> spawns
    // since process start or the last reset. Every run_git/run_git_bounded
    // spawn counts, whichever label it ran under. The counter's mutex is a
    // leaf (one increment / one copy), safe under any lock.
    [[nodiscard]] std::map<std::string, std::uint64_t> git_spawn_counts();
    void reset_git_spawn_counts(); // tests
    // Monotonic count of run_git spawns made on the CALLING thread, ever: a
    // pass measures its own spawns as the difference across its run, exact
    // even while other threads spawn git concurrently.
    [[nodiscard]] std::uint64_t git_spawns_on_this_thread();

    // Monotonic count of the path normalisations the worktree-to-session join
    // (build_session_lookup, any_running_session_for_working_dir) made on the CALLING thread -- the counting seam that
    // shows the join is linear in (records + queried worktrees), not their product.
    [[nodiscard]] std::uint64_t path_normalizations_on_this_thread();

    // This module's one git runner (run_git), exposed: `git <args>` in
    // `cwd`, combined stdout+stderr and the exit code. Waits at most
    // `timeout_ms` on the child's own process handle; on timeout it kills
    // THAT child (AgentProcess::kill -- its own HANDLE plus the exact-PID
    // descendant walk and the job members it created, never anything by
    // name), logs `run_git timeout` with the label and argv to server.log,
    // and returns an Error -- it never blocks forever. `on_spawned`
    // (optional, a test seam) receives the child's pid right after spawn,
    // while run_git still holds the child's process handle open (so the
    // pid cannot be reused while the callback runs).
    [[nodiscard]] std::expected<std::pair<int, std::string>, Error> run_git_bounded(const std::filesystem::path& cwd,
        const std::vector<std::string>& args, int timeout_ms, const std::function<void(long long pid)>& on_spawned = {});

    // THE injectable git runner
    // (tests only): while a ScopedGitRunnerOverride is alive, every run_git /
    // run_git_bounded / list_worktrees call whose ScopedGitLogLabel key (the
    // label up to its first space) equals `label` goes to `runner` instead of
    // spawning git -- on ANY thread, so a background refresher is reached too.
    // The runner gets the call's cwd, argv and timeout; std::nullopt hands
    // that one call on to the real git. A replaced call is not a spawn: it is
    // not counted in git_spawn_counts() and `on_spawned` is not called. A
    // call with stdin (run_git_bounded_with_input) is never replaced.
    // Process-global, one override at a time (a second one refuses with
    // std::logic_error); the runner is called with no lock held, and its
    // owner must make sure no call is still inside it when the override is
    // destroyed (stop the thread that calls it first).
    using GitRunnerResult = std::expected<std::pair<int, std::string>, Error>;
    using GitRunner =
        std::function<std::optional<GitRunnerResult>(const std::filesystem::path& cwd, const std::vector<std::string>& args, int timeout_ms)>;
    class ScopedGitRunnerOverride
    {
    public:
        ScopedGitRunnerOverride(std::string label, GitRunner runner);
        ~ScopedGitRunnerOverride();
        ScopedGitRunnerOverride(const ScopedGitRunnerOverride&) = delete;
        ScopedGitRunnerOverride& operator=(const ScopedGitRunnerOverride&) = delete;
    };

    // run_git_bounded for a git command that
    // reads its work from stdin (`git check-ignore --stdin -z`): `input` is
    // written whole, stdin is closed, and the child is waited for, all inside
    // ONE `timeout_ms` bound. It is the SAME runner (run_git, one spawn site:
    // argv, no shell, the label, the spawn census, the kill of that one child
    // on timeout and the `run_git timeout` server.log line), not a second
    // spawn path. Two differences, both because the caller parses the
    // answer: stdout and stderr are returned apart, and an input that could
    // not be delivered whole is an Error even when git then exits 0 -- an
    // answer to half a question is never handed back.
    struct GitInputResult
    {
        int exit_code = 0;
        std::string output;       // stdout only
        std::string error_output; // stderr
    };
    [[nodiscard]] std::expected<GitInputResult, Error> run_git_bounded_with_input(const std::filesystem::path& cwd,
        const std::vector<std::string>& args, const std::string& input, int timeout_ms);

    // At most this many is_worktree_clean_cached scans run git at the same
    // time, process-wide (every overlapping poll shares the same slots).
    inline constexpr int kWorktreeScanMaxConcurrentGit = 4;

    struct WorktreeCleanCacheOptions
    {
        std::chrono::milliseconds ttl{60000};
        std::string log_label = "worktrees-route";
    };

    struct CachedWorktreeClean
    {
        // is_worktree_clean's own answer (errors included -- a failing or
        // timed-out git is cached for the TTL too, so a wedged repo is
        // not re-spawned on every poll). Meaningless when `missing`.
        std::expected<bool, Error> clean{false};
        bool cached = false;  // served from the cache -- no git spawned
        bool missing = false; // directory absent -- never scanned; a prunable registration
    };

    // is_worktree_clean behind a per-path TTL cache (key: the normalized
    // path; an entry recorded for a different base_commit is a miss) and
    // the kWorktreeScanMaxConcurrentGit limiter.
    // An entry is also keyed by the worktree's own
    // HEAD and index mtimes when it was taken -- a commit, checkout, reset
    // or stage before the TTL ends is a miss; an unchanged stamp never
    // extends an entry past the TTL. A worktree whose
    // directory does not exist is never scanned (and never cached, so it
    // is reported again the moment it reappears). The cache's own mutex
    // is a leaf: never held across git, filesystem IO or any other lock.
    [[nodiscard]] CachedWorktreeClean is_worktree_clean_cached(
        const std::filesystem::path& worktree_path, const std::string& base_commit, const WorktreeCleanCacheOptions& options = {});

    // Drops every cached verdict for `path`, for any worktree under it, and
    // for the worktree containing it (a session whose working_dir is a
    // subdirectory). Cheap, lock-leaf: safe under dispatch_mutex_. Called
    // when a session under that worktree reports, exits, is stopped or is
    // deleted.
    void invalidate_worktree_clean_cache(const std::filesystem::path& path);
    void clear_worktree_clean_cache(); // tests

    struct WorktreeScanStats
    {
        int in_flight = 0;      // scans holding a git slot right now
        int peak_in_flight = 0; // high-water mark since the last reset
        std::uint64_t scans = 0; // git scans actually run (cache misses)
        std::uint64_t hits = 0;  // answers served from the cache
    };
    [[nodiscard]] WorktreeScanStats worktree_scan_stats();
    void reset_worktree_scan_stats(); // tests
    // Test seam: called by every scan while it HOLDS a git slot, before its
    // git calls. Empty (the default) = nothing.
    void set_worktree_scan_hook_for_test(std::function<void(const std::filesystem::path&)> hook);

    // Supplies the disk cost that changed worktrees are listed with, next
    // to their age.
    // A plain recursive std::filesystem walk summing every regular
    // file's byte size (symlinks/directories themselves not counted) —
    // deliberately not `git count-objects` or similar (a worktree's real
    // disk footprint includes build artifacts and other untracked
    // content a git-object-count would miss entirely, and that untracked
    // bulk is exactly what an abandoned worktree accumulates). Best-
    // effort: a directory or file that can't be stat'd (permissions, a
    // mid-delete race) is skipped rather than failing the whole walk —
    // this is an informational number surfaced on a dashboard, never a
    // correctness or security boundary, so an undercount is an acceptable
    // failure mode and a thrown exception is not.
    //
    // Never recurses into a reparse point (a junction/symlink): this is
    // `std::filesystem::recursive_directory_iterator`'s own default
    // (no `follow_directory_symlink` option is ever set here) — the ONE
    // property `worktree_disk_usage_split` below leans on to keep
    // `<worktree>/build`'s central-scheme junction from being walked
    // twice over.
    //
    // Capped, same spirit as
    // BuildProfileDetector.cpp's own marker-scan skip-list (`.git`,
    // `node_modules`, ...): a directory whose name is one of a small
    // denylist has its OWN bytes counted (it's still a real entry) but is
    // never recursed INTO, via `recursive_directory_iterator::
    // disable_recursion_pending()` — deliberately a SMALLER list than the
    // detector's own (no "build"/"target"/"dist": this function is
    // reused to measure a worktree's `build/` directory itself via
    // `worktree_disk_usage_split`'s own call on `worktree_build_dir()`,
    // so a name this generic could never safely appear on it without
    // corrupting THAT measurement). `node_modules`/`.git` are the
    // only two applied:
    // a real, if approximate, per-worktree number in low-single-digit
    // milliseconds beats an exact one that takes seconds against a repo
    // with a vendored `node_modules` tree — same "undercount is
    // acceptable, hanging the request is not" tier as everything else in
    // this comment.
    [[nodiscard]] std::uint64_t worktree_disk_usage_bytes(const std::filesystem::path& worktree_path);

    // The `git` MCP tool's `worktree_list` action's own
    // mechanism, mechanically parsing `git worktree list --porcelain`
    // (the same command is_worktree_registered, Worktree.cpp's own
    // private helper, already substring-searches; this is the real
    // structured parse the tool's `worktree_list` action needs to return
    // actual rows instead of a yes/no). One entry per worktree git itself
    // knows about for `repo_root` — including `repo_root`'s own main
    // checkout (git worktree list always lists it first), so a caller
    // that only wants LINKED worktrees must filter that one out itself
    // (e.g. by path). `branch` is "" for a detached-HEAD worktree (git's
    // own porcelain output has no `branch` line for one) rather than a
    // fabricated placeholder.
    struct WorktreeListEntry
    {
        std::filesystem::path path;
        std::string branch;       // "" = detached HEAD
        std::string head_commit;
    };
    [[nodiscard]] std::expected<std::vector<WorktreeListEntry>, Error> list_worktrees(const std::filesystem::path& repo_root);

    // While one of these is alive on the
    // CURRENT thread, list_worktrees answers every repo_root that shares a
    // common git dir (git_common_dir_of: the primary checkout, any nested
    // subdirectory registered as its own repo, any linked worktree) from ONE
    // `git worktree list --porcelain` -- the listing is the same output for
    // all of them. Scope it to one pass/tick (the reap ticks do), so a
    // listing is never older than the pass that took it; remove_worktree
    // drops the shared listing of its own repo (forget). Thread-local, no
    // lock. Nests (an inner share hides the outer one for its lifetime).
    class ScopedWorktreeListShare
    {
    public:
        struct State;
        ScopedWorktreeListShare();
        ~ScopedWorktreeListShare();
        ScopedWorktreeListShare(const ScopedWorktreeListShare&) = delete;
        ScopedWorktreeListShare& operator=(const ScopedWorktreeListShare&) = delete;
        // Drops the current thread's shared listing for repo_root's repo (no-op without a share).
        static void forget(const std::filesystem::path& repo_root);

    private:
        std::unique_ptr<State> state_;
        State* previous_ = nullptr;
    };

    // orchestrator(action="changes")'s own
    // mechanism: `git status --porcelain` and `git diff HEAD --stat` of
    // ANY working directory, not necessarily a Kaarne-managed worktree (a
    // session's own working_dir may just be the repo's main checkout).
    // Distinct from is_worktree_clean above: that one excludes the
    // provisioning manifest and answers a yes/no "safe to auto-remove"
    // question; this is a human/agent-facing "what's changed here" read,
    // so it returns git's raw text verbatim — provisioning scaffolding
    // included, nothing filtered — and lets the caller decide what to do
    // with it. Errs toward an Error only on a genuine git failure (a
    // nonzero exit code, or the process not starting/timing out at all);
    // "clean, nothing to show" is empty strings, not an error.
    struct WorkingDirChanges
    {
        std::string status;    // `git status --porcelain`
        std::string diff_stat; // `git diff HEAD --stat`
    };
    [[nodiscard]] std::expected<WorkingDirChanges, Error> read_working_dir_changes(const std::filesystem::path& working_dir);

    // Resolves an arbitrary git ref (branch, tag, commit, "HEAD") to its
    // commit sha via `git rev-parse`, run with `context_path` as cwd —
    // works whether `context_path` is a main checkout or a linked
    // worktree, since both resolve refs against the same shared object
    // store. Exists for callers that need `is_worktree_clean`'s
    // `base_commit` but, unlike create_worktree's own caller, never
    // recorded one at creation time — e.g. the `git` tool's
    // `worktree_remove` action, asked to remove a worktree Kaarne didn't
    // necessarily create itself, where "the ref it was created from" is
    // unknowable and the caller-supplied (or HEAD-defaulted) `ref`
    // argument is the documented, honest substitute.
    [[nodiscard]] std::expected<std::string, Error> resolve_commit(const std::filesystem::path& context_path, const std::string& ref);

    // The committer
    // timestamp (unix seconds, `git show -s --format=%ct`) of `ref`, run
    // with `context_path` as cwd, same shape as resolve_commit above.
    // `build action=attest` refuses a gate log whose own mtime is not
    // later than this: a log written before the commit existed cannot be
    // a gate OF that commit.
    [[nodiscard]] std::expected<std::int64_t, Error> resolve_commit_time(const std::filesystem::path& context_path, const std::string& ref);

    // `git merge-base --is-ancestor <ancestor> <descendant>` run with
    // `context_path` as cwd. true = exit 0 (ancestor, or the same commit),
    // false = exit 1 (not an ancestor -- a sibling branch); any other exit
    // (128: a commit this object store doesn't know) is an Error, so the
    // caller can tell "not in my lineage" from "couldn't tell".
    [[nodiscard]] std::expected<bool, Error> commit_is_ancestor(
        const std::filesystem::path& context_path, const std::string& ancestor, const std::string& descendant);

    // The ONE place "the build
    // dir of THIS worktree" is resolved —
    // every existing caller (is_worktree_clean, the
    // reaper below, any future build-launcher) keeps working unchanged.
    // Link-aware, in this priority order, so a worktree already on the
    // NEW central scheme, a worktree still on the OLD plain scheme (any
    // worktree provisioned before the central scheme existed), and a brand-new not-yet-built worktree
    // all resolve to the right answer with one function:
    //   1. `<worktree_path>/build` is already a reparse point (an NTFS
    //      junction this module's own provisioning created, or — off
    //      Windows — a plain symlink), detected via is_reparse_point
    //      (its own header comment explains why that's the Win32-
    //      attribute-bit check, never a std::filesystem::is_symlink call
    //      — the shipped MSVC STL classifies a junction as its own
    //      `file_type::junction`, NOT `file_type::symlink`, so is_symlink
    //      alone silently misses one): resolve to its REAL target via
    //      read_symlink (which reads the reparse buffer generically and
    //      doesn't care which of the two tags produced it, unlike
    //      is_symlink's own type classification) rather than recomputing
    //      a fresh candidate, so this always answers "wherever it
    //      actually IS," even if repo-slug/branch-slug derivation would
    //      disagree today. One exception: a DANGLING link
    //      of a worktree under central_worktrees_root() that does not name
    //      its central dir under the current build_root() (the roots
    //      moved) answers the candidate of 3, so nothing is ever created
    //      at the old place.
    //   2. `<worktree_path>/build` exists and is a REAL directory (no
    //      link): that plain directory IS the build dir — never
    //      silently redirect an existing directory's real content to a
    //      different path out from under a caller that's about to
    //      measure or delete it.
    //   3. Nothing at `<worktree_path>/build` yet: the candidate a fresh
    //      provision_worktree call (or the CMakeUserPresets.json it
    //      writes) resolves to — `build_root() / repo-slug / branch-slug`
    //      — repo-slug is worktree_path's own PARENT directory's name,
    //      sanitized (that parent IS repo_worktree_subdir_name(repo_root)
    //      by construction: create_worktree lays worktrees out at
    //      `central_worktrees_root() / repo_dir_name / name`); branch-
    //      slug is worktree_path's own LEAF directory name, sanitized —
    //      which for every Kaarne-managed worktree already equals
    //      sanitize_identifier(the branch's own "kaarne/" suffix), since
    //      resolve_worktree_name sanitizes `name` before create_worktree
    //      ever uses it for either the directory OR
    //      worktree_branch_name(name)'s "kaarne/"+name -- and then capped at
    //      kMaxCentralBuildDirNameLen. Concurrent-
    //      collision note: TWO
    //      worktrees alive at once can never resolve to the same
    //      branch-slug, because create_worktree always does `git worktree
    //      add -b <branch>` and git itself refuses to create a branch
    //      name that already exists or check out a branch already
    //      checked out elsewhere — per-branch central build-dir sharing
    //      is safe for concurrency BY CONSTRUCTION, which is why this
    //      function has no runtime "detect and suffix" step: git's own
    //      worktree-branch exclusivity invariant already is that check.
    //      Sequential reuse ("a re-launched session on the same
    //      branch finds a warm incremental build") is the INTENDED
    //      sharing — only the daily reaper sweep ever clears it.
    [[nodiscard]] std::filesystem::path worktree_build_dir(const std::filesystem::path& worktree_path);

    // The longest folder name a
    // worktree's central build dir gets; with the ruled roots a release-package
    // object path then stays at 259. A longer worktree name keeps its first 18
    // characters + '-' + the 8-hex FNV-1a of the whole name. The worktree
    // folder and the branch keep the full name; a worktree already linked to a
    // live folder under its full name keeps that folder.
    inline constexpr std::size_t kMaxCentralBuildDirNameLen = 27;

    // worktree_disk_usage_bytes' own split: checkout vs build — the
    // reaper's "disk cost" columns need both separately (build/ is always
    // reclaimable; checkout bytes are what a human weighs against a
    // changed worktree's age). `build_bytes` is worktree_disk_usage_bytes
    // of worktree_build_dir(worktree_path) alone (0 if absent);
    // `checkout_bytes` is everything else (the whole-tree total minus
    // that, floored at 0 — a defensive guard, not a real code path).
    struct WorktreeDiskUsage
    {
        std::uint64_t checkout_bytes = 0;
        std::uint64_t build_bytes = 0;
    };
    [[nodiscard]] WorktreeDiskUsage worktree_disk_usage_split(const std::filesystem::path& worktree_path);

    // Whether `path`
    // itself is a reparse point (a Windows junction/directory-symlink, or
    // a POSIX symlink): a directory_iterator/`git worktree list` entry
    // that is one is NEVER safe to compose a child path onto and delete,
    // because the OS resolves the reparse point while parsing/opening the
    // REST of that composed path (`<link>/build` is a perfectly walkable
    // path through the link at the OS level — this is not something
    // recursive_directory_iterator's own follow_directory_symlink option
    // governs, since the reparse point here is an intermediate/leaf
    // component being opened directly, not something walked INTO by a
    // recursive walk). Windows: GetFileAttributesW & FILE_ATTRIBUTE_
    // REPARSE_POINT — checks the entry itself, never resolves through it.
    // POSIX: std::filesystem::is_symlink. Returns false (never a reparse
    // point "as far as we can tell") if the path can't even be stat'd —
    // the exists()/is_directory() guards every caller already has handle
    // "gone," this is purely about the reparse-point question.
    //
    // This is
    // the ONE "is this a link I should treat specially" check in the
    // whole file — the build_root() junction machinery once
    // carried a second, near-duplicate helper (`is_reparse_link`, since
    // removed) built on `std::filesystem::symlink_status` +
    // `is_symlink`/`file_type::junction` instead of the Win32 attribute
    // bit this function checks directly. That alternate route is a real
    // footgun worth recording: the shipped MSVC STL classifies an NT
    // junction as its OWN `file_type::junction`, NOT `file_type::symlink`
    // — a bare `std::filesystem::is_symlink` check silently misses every
    // junction `create_junction` (Worktree.cpp) makes.
    // `is_reparse_point`'s own
    // GetFileAttributesW/FILE_ATTRIBUTE_REPARSE_POINT check sidesteps the
    // whole classification question and is what every junction-detection
    // call site in this file uses now, never a std::filesystem type check.
    [[nodiscard]] bool is_reparse_point(const std::filesystem::path& path);

    // `candidate`
    // (after std::filesystem::weakly_canonical, which resolves any
    // symlinks/junctions along the way, including a reparse point as the
    // path's own final component) must land strictly UNDER `root` (also
    // weakly_canonical'd, so both sides compare resolved-to-resolved) —
    // the real "never any path outside the configured worktree root"
    // check, as opposed to reap_worktrees' own pre-existing lexical
    // prefix compare on git's un-resolved porcelain text, which a reparse
    // point or a literal `..` component can both defeat. Returns false
    // (never "safe") if either side fails to resolve at all — an unknown
    // location is never treated as inside the root.
    [[nodiscard]] bool resolves_under(const std::filesystem::path& root, const std::filesystem::path& candidate);

    // The retry pattern of tests/support/TempDir.hpp's
    // destructor, for the exact failure this exists
    // for: an AV/indexer/child process can transiently hold a handle
    // open under load, surfacing as EACCES/EBUSY/ERROR_SHARING_VIOLATION-
    // shaped std::filesystem::remove_all failures that clear up on their
    // own within tens of milliseconds. `max_attempts`/`pause` default to
    // TempDir's own values (5 attempts, 50ms apart). Returns true
    // once `dir_path` is confirmed gone (including "never existed" —
    // deleting nothing is success, not a retry target); false only if it
    // still exists after every attempt.
    //
    // Retries ONLY the sharing/locked error class: Windows ERROR_SHARING_VIOLATION(32)/
    // ERROR_LOCK_VIOLATION(33) always, ERROR_ACCESS_DENIED(5) only while
    // `dir_path` still exists afterward (a real, permanent permissions
    // problem doesn't clear up by waiting); POSIX EBUSY/EACCES. Anything
    // else fails fast on the FIRST attempt rather than burning all
    // `max_attempts` on an error retrying can never fix, and is logged
    // (this function's own small `.kaarne/server.log` writer, the same
    // "multiple independent writers into one file" convention
    // PeriodicBackup.cpp/ToolsOrchestrator.cpp's own loggers already
    // use) with the error code — the caller's `reason` text still decides
    // what a persistent failure means for ITS OWN reporting, this is
    // purely the file-log trail for a human debugging a stuck delete.
    //
    // `dir_path` itself being a reparse point is a distinct case (a
    // junction planted where a plain `build/` directory is expected —
    // the central build-dir scheme deliberately does this on
    // purpose): removes ONLY the link itself (std::filesystem::remove —
    // on Windows, RemoveDirectoryW deletes a junction/directory-symlink
    // without ever touching what it points at) and never calls remove_all
    // through it, so whatever the link's target is (which can be anywhere
    // on the filesystem) is left completely untouched.
    [[nodiscard]] bool remove_directory_with_retry(
        const std::filesystem::path& dir_path, int max_attempts = 5, std::chrono::milliseconds pause = std::chrono::milliseconds(50));

    // What
    // reap_worktrees below knows about a candidate worktree's owning
    // session, injected by the caller so this module stays exactly as
    // Storage-independent as the rest of Worktree.cpp (see this file's
    // own top comment on why repo-identity/session resolution never
    // lives here). `session_id`/`status` empty together means no
    // agent_session row matched this worktree at all; `status` is
    // "running" | "exited" | "killed" otherwise (agent_session.status's
    // own CHECK constraint vocabulary, Schema.cpp — there is no "failed"
    // status in that vocabulary today; a session that never reached
    // "running" simply never gets one, which reap_worktrees treats the
    // same as "not running").
    struct ReapSessionInfo
    {
        std::string session_id;
        std::string status;
    };
    // Given a worktree's absolute path, returns what Kaarne's DB says
    // about the session that owns it (an EXACT working_dir match, see
    // build_session_lookup below — there is no second, weaker join key:
    // the "session-<12hex>"
    // auto-generated worktree dir name is NOT derived from any
    // session_id at all — generate_session_slug, Worktree.cpp, draws
    // from its own independent std::random_device — so a dir-name-based
    // fallback would match no real session and be
    // pure noise, never a real join key), or a default-
    // constructed ReapSessionInfo{} for "no row has this working_dir."
    using ReapSessionLookup = std::function<ReapSessionInfo(const std::filesystem::path& worktree_path)>;

    // One flat row build_session_lookup (below) joins against — a plain
    // copy of whatever fields a caller's own agent_session query already
    // has (Storage::AgentSessionRow's session_id/status/working_dir,
    // untouched by this module — see this file's own top comment on why
    // Storage types never appear here directly).
    struct ReapSessionRecord
    {
        std::string session_id;
        std::string status;      // "running" | "exited" | "killed"
        std::string working_dir; // "" = unset/unknown
    };

    // A worktree accumulates MULTIPLE
    // agent_session rows over its life (an Implementer stops, a Verifier
    // is launched into the exact same working_dir right after — Kaarne's
    // own normal verify flow), so "does this working_dir have a live
    // session" can never be answered from just one joined row: whichever
    // row a fetch happens to return first for that working_dir might be
    // the killed Implementer while a running Verifier sits later in the
    // same list. True iff ANY record whose working_dir normalizes
    // (normalize_for_join — forward slashes, no trailing slash, the exact
    // comparison build_session_lookup's own join already uses below) to
    // `working_dir` has status=="running". Shared by build_session_lookup
    // below (which already has its whole records snapshot in hand) AND by
    // Server::try_cleanup_worktree's own DB-fallback guard (ApiRoutes.cpp),
    // which has the identical single-row assumption on a
    // DIFFERENT fetch (its own single `Storage::get_agent_session` row)
    // and must pull its own records snapshot to call this the same way.
    // A session that still owns its working dir. A 'sleeping'
    // session has no process but resumes in that tree, so every reap guard
    // treats it exactly like a running one. (Orchestrator does not depend on
    // Storage's agent_session_status_is_open, which says the same.)
    [[nodiscard]] constexpr bool reap_status_holds_worktree(std::string_view status)
    {
        return status == "running" || status == "sleeping";
    }

    [[nodiscard]] bool any_running_session_for_working_dir(
        const std::vector<ReapSessionRecord>& records, const std::filesystem::path& working_dir);

    // The ONE place the reaper's join logic
    // lives, so the admin CLI (AdminCli.cpp's `--reap-worktrees`), the
    // dashboard process's own daily tick (Mcp::Server), and any future
    // caller can never drift into two different answers for "does this
    // worktree belong to a session": each fetches its own agent_session
    // rows (a different Storage::Database connection in each case — see
    // the two call sites' own comments for why) and maps them into
    // ReapSessionRecord, then calls this once. Joins per worktree by an
    // EXACT (normalized — forward slashes, no trailing slash) match
    // against `working_dir` ONLY — no dir-name fallback (see
    // ReapSessionLookup's own comment for why that was ruled out). "No
    // row has this working_dir" is a real, valid outcome (a worktree the
    // `git` tool created directly, never through a launch route that
    // recorded a session row against it, or a session row this DB
    // connection's workspace scope doesn't see) — reap_worktrees treats
    // it exactly like an exited/killed session (or one whose
    // session row is gone), never as "running." Captures
    // `records` by shared_ptr so the returned std::function stays cheap
    // to copy and outlives the caller's own temporary vector.
    // Among every record matching a given
    // working_dir, a RUNNING one always wins regardless of fetch order
    // (any_running_session_for_working_dir above) — only when none of
    // them are running does this fall back to the first match, purely for
    // ReapEntry's own session_id/status reporting columns.
    [[nodiscard]] ReapSessionLookup build_session_lookup(std::vector<ReapSessionRecord> records);

    // One entry per LINKED worktree the per-repo cap
    // actually counted against `cap.value`, so a refusal can name the
    // exact sessions blocking a launch (path + session id + status)
    // instead of just a bare number a caller has no way to act on.
    struct RunningWorktreeEntry
    {
        std::filesystem::path path;
        std::string session_id;
        std::string status; // always "running" -- see list_running_worktrees_for_repo below
    };

    // The per-repo worktree cap's own ground truth: every LINKED
    // worktree `git worktree list` reports for `repo_root` (its own main
    // checkout, always first, is never counted — list_worktrees' own doc
    // comment) whose owning agent_session — build_session_lookup's exact
    // (normalized) working_dir join against the caller-fetched `records`
    // snapshot — is currently "running". An exited session's worktree,
    // or one whose session was already deleted (no matching record at
    // all), is never counted here regardless of whether `git worktree
    // remove` has actually caught up with it yet on disk — counting rows
    // instead of live sessions is exactly the stale-cap bug this
    // function exists to not repeat. `repo_root` must already be
    // resolved through resolve_canonical_repo_root by the caller (this
    // function performs no resolution of its own — see that function's
    // own header comment for why a raw, possibly-nested `working_dir` is
    // the wrong thing to hand `git worktree list` for a per-repo cap: it
    // would silently label a shared repo's true count against whichever
    // session-slug bucket the CALLING session happens to sit in instead
    // of the repo's own canonical one, though the underlying `git
    // worktree list` result is identical either way — one shared
    // `.git`). A `list_worktrees` failure (repo_root not a git repo, a
    // transient git-spawn error) degrades to an empty result rather than
    // refusing a launch over an unrelated git-plumbing hiccup — the cap
    // is a soft headroom guard, not a security boundary, so an
    // undercount here is an acceptable failure mode and a spurious
    // refusal is not.
    [[nodiscard]] std::vector<RunningWorktreeEntry> list_running_worktrees_for_repo(
        const std::filesystem::path& repo_root, const std::vector<ReapSessionRecord>& records);

    // best-effort
    // attribution for a shared-`.git/config` change check_git_config_drift
    // just flagged: there is no per-process audit trail of which
    // worktree's own `git` subprocess actually performed the write, only
    // relative timing, so this guesses by proximity, never by certainty
    // ("a plausible-nearest-session guess ... not
    // a guarantee"). Among `running_worktrees` (list_running_worktrees_for
    // _repo's own result for the same repo_root), compares each entry's
    // own worktree DIRECTORY last-write-time against `config_written_at`
    // (the shared config FILE's own last-write-time, read by the caller)
    // and returns the session_id of whichever is closest — but ONLY if
    // that closest candidate falls within `window` of it; outside the
    // window there is no plausible link at all, and this returns
    // std::nullopt rather than naming an arbitrary session. Pure function
    // over caller-supplied timestamps (no filesystem access of its own)
    // so it's cheap to unit-test with fabricated file_time_type values.
    [[nodiscard]] std::optional<std::string> best_effort_attribute_git_config_write(
        const std::vector<RunningWorktreeEntry>& running_worktrees, std::filesystem::file_time_type config_written_at,
        std::chrono::seconds window = std::chrono::minutes(15));

    // One agent_session row as the session-AGE reaper (reap_terminal_
    // session_worktrees, below) and the sweep's live guard (SweepLiveGuard,
    // just below) read it -- the caller maps its own Storage rows into this
    // (Orchestrator::load_session_age_records does it for the daemon/CLI).
    struct SessionAgeRecord
    {
        std::string session_id;
        std::string status;      // "running" | "sleeping" | "exited" | "killed"
        std::string working_dir; // "" = unrecorded
        std::string closed_at;   // storage "YYYY-MM-DD HH:MM:SS" UTC, "" = never closed / unknown
        std::string updated_at;  // fallback terminal time when closed_at is empty (a pre-closed_at row)
        std::optional<std::int64_t> os_pid;
        // The row carries a captured external session id -- with status
        // running|exited|sleeping that is the board's own `resumable` predicate (AgentSessionJson.cpp).
        bool resumable = false;
    };

    // reap_worktrees decides from a session snapshot its caller
    // took once, at the start of a sweep that can run for 10-15 minutes
    // over several repos (the daemon's run_sweep). A worktree created
    // during the sweep, or one whose session closed a few hours ago, is not
    // "running" in that snapshot. So every build-dir delete the sweep makes
    // (a registered worktree's build/, a stray directory's build/, the
    // third pass's orphan central build dir) first asks
    // sweep_build_hold_reason, which re-reads the rows fresh and applies the
    // session-age pass's own STALE rule.
    //
    // hold_hours <= 0 = guard off: the unguarded behaviour, for callers with no
    // database (unit tests of the other guards, the CLI today).
    // The daemon's sweep passes session_reap_after_hours (24 when that
    // setting is 0).
    struct SweepLiveGuard
    {
        double hold_hours = 0.0;
        // Re-reads every agent_session row, right before the delete. Empty =
        // no database re-check (only the on-disk age check below runs).
        // nullopt = the re-read failed -> the build dir is KEPT.
        std::function<std::optional<std::vector<SessionAgeRecord>>()> refresh_records;
        // Test seams: nullopt = system_clock::now(); empty = is_local_pid_alive.
        std::optional<std::chrono::system_clock::time_point> now;
        std::function<bool(std::int64_t)> pid_alive;
    };

    // The build dir `build_dir` of the worktree `worktree_path` (which may
    // no longer exist -- the third pass) is KEPT, with the returned reason,
    // when the guard is on and ANY of these holds:
    //   * refresh_records fails;
    //   * a fresh row for that exact working_dir is running or sleeping, is
    //     exited/killed with a still-alive os_pid, has an unknown status or
    //     an unparseable close time, or closed less than hold_hours ago
    //     (the STALE rule of reap_terminal_session_worktrees, the same
    //     classifier -- not a copy);
    //   * the youngest on-disk signal is younger than hold_hours: the
    //     worktree dir, its git admin HEAD and logs/HEAD, the build dir and
    //     its immediate children, and the branch reflogs
    //     <git_common_dir>/logs/refs/heads/kaarne/<leaf>. This is
    //     what keeps a worktree with no row yet (created a few seconds
    //     before its launch row) and an empty build dir of a fresh session.
    // nullopt = may be reclaimed. `git_common_dir` may be empty (no reflog
    // check).
    [[nodiscard]] std::optional<std::string> sweep_build_hold_reason(
        const std::filesystem::path& worktree_path, const std::filesystem::path& build_dir,
        const std::filesystem::path& git_common_dir, const SweepLiveGuard& guard);

    // One row of reap_worktrees' own report — the "table (path, session,
    // status, age, checkout bytes, build bytes, action, reason)" the
    // report is specified to carry, exactly. `action` is one of
    // "skip" | "delete_build" | "delete_build_and_worktree" |
    // "informational" (the shared
    // cargo-target-dir entry: reported, never acted on, dry_run or real
    // pass alike) — in dry-run mode, what WOULD happen; in a real pass,
    // what DID happen (a failed
    // delete downgrades the action and says so in `reason`, it never
    // silently claims success). `stray` marks a directory found under the
    // worktree root that `git worktree list` no longer registers at all —
    // see reap_worktrees' own comment for why a stray directory's
    // checkout is never removed by this function, only its build/.
    struct ReapEntry
    {
        std::filesystem::path path;
        std::string session_id;
        std::string session_status;
        double age_hours = 0.0;
        std::uint64_t checkout_bytes = 0;
        std::uint64_t build_bytes = 0;
        std::string action;
        std::string reason;
        bool stray = false;
        // The branch `git worktree list`
        // reports for a registered worktree ("" = detached HEAD, a stray
        // directory, or a central build dir with no worktree), and whether a
        // real-pass delete of this entry's build dir was attempted and failed
        // (the entry stays action "skip", as before; this only lets the log
        // tell a failed delete from a plain hold).
        std::string branch;
        bool delete_failed = false;
    };

    struct ReapReport
    {
        std::vector<ReapEntry> entries;
        std::uint64_t build_bytes_freed = 0;
        std::uint64_t checkout_bytes_freed = 0;
        int build_dirs_deleted = 0;
        int worktrees_removed = 0;
        bool dry_run = true;
    };

    // The
    // sweep used to log per-repo totals only. One line per entry of a REAL
    // pass whose action deleted (or tried to delete) something, in the
    // session-reap format:
    //   worktree-reap removed|build-only|failed worktree=<path> branch=<b>
    //   session=<id|none> status=<s|none> age_h=<x> reason="<reason>" bytes=<n>
    // removed = action delete_build_and_worktree (checkout + build; the
    // sweep no longer produces it, kept for completeness),
    // build-only = delete_build that happened, failed = a delete that failed
    // (bytes=0). bytes is what was freed. nullopt for every other entry
    // (skip, informational) and for any entry of a dry run.
    [[nodiscard]] std::optional<std::string> format_reap_entry_log_line(const ReapEntry& entry, bool dry_run);
    // Every log line one repo's sweep pass writes: the per-entry lines above in
    // report order, then the per-repo summary line. The summary keeps its
    // fields and wording ("worktree-reap repo=<r> entries=... checkout_bytes_
    // freed=<n>") and gains ` snapshot_at=<snapshot_at>` as its last field --
    // the time the session snapshot behind this pass was taken.
    [[nodiscard]] std::vector<std::string> format_reap_sweep_log_lines(
        const std::filesystem::path& repo_root, const ReapReport& report, std::string_view snapshot_at);

    // The ONE reaper: every call site that
    // wants "clean up worktrees nobody's using" (the admin CLI's
    // `--reap-worktrees`, the dashboard process's own daily tick) goes
    // through this single function rather than growing a second
    // implementation. Enumerates `git worktree list --porcelain` for `repo_root`
    // (excluding repo_root's own main checkout — never touched) PLUS any
    // stray directory sitting directly under this repo's own worktree-
    // root slot (central_worktrees_root() / <sanitized repo_root
    // filename> — the exact same derivation create_worktree itself uses,
    // recomputed here rather than threaded through as a parameter so the
    // two can never drift apart) that git no longer lists at all — a
    // worktree `git worktree remove`/`prune` already forgot about for
    // some other reason, or one whose .git administrative link broke.
    //
    // For each candidate, `session_lookup` answers "what does Kaarne's DB
    // say about the session that owns this path" (see ReapSessionLookup's
    // own comment). Classification:
    //   - session status "running": ALWAYS skip, untouched — reason
    //     records which session. This is the one hard safety rule no
    //     `dry_run=false` pass may ever cross.
    //   - session "exited"/"killed", OR no agent_session row at all: not
    //     running, so this candidate is in scope. A REGISTERED worktree's
    //     checkout is checked against the unchanged
    //     is_worktree_clean rule, using repo_root's CURRENT HEAD as the
    //     comparison commit — the exact same "honest stand-in for the
    //     creation ref" convention ToolsGit.cpp's `worktree_remove`
    //     action already uses for a worktree with no recorded base_commit
    //     of its own (this sweep is a fresh CLI/periodic-tick invocation
    //     with no in-memory WorktreeInfo from creation time either, so it
    //     has exactly the same gap that convention exists to cover).
    //     SUPERSEDED: the
    //     sweep no longer removes ANY checkout, changed or unchanged, and
    //     no longer runs is_worktree_clean. Only build/ is reclaimed
    //     ("delete build/ -- always -- it is regenerable"), after
    //     sweep_build_hold_reason (see `live_guard` below) clears it; the
    //     `<worktree>/build` junction stays. Checkout removal belongs to
    //     reap_terminal_session_worktrees, the session-age pass, which
    //     applies the STALE rule. `worktrees_removed` and
    //     `checkout_bytes_freed` therefore stay 0 and no entry is ever
    //     "delete_build_and_worktree".
    //   - a STRAY directory (not registered with git at all): there is no
    //     git-backed "is this actually unchanged" answer possible for it,
    //     so its checkout is NEVER removed by this function regardless of
    //     session status — only build/ inside it (still just as
    //     regenerable) is reclaimed, and the directory is always listed
    //     with reason "stray" for a human to look at.
    //
    // BEFORE any of the above: every candidate (registered or stray) is
    // checked against is_reparse_point/resolves_under
    // — a reparse point (symlink/junction) or a path that
    // doesn't resolve strictly under central_worktrees_root()/<repo-slug>
    // is always reported action=skip, reason "reparse point / resolves
    // outside the worktree root," and NEVER touched, dry-run or real
    // alike, before even a disk-usage/age stat is taken (an implicit
    // traversal through the reparse point, even a read-only one). See
    // remove_directory_with_retry's own matching guard for the distinct
    // "a REGISTERED worktree's own build/ is itself a reparse point"
    // case the central build-dir scheme deliberately creates on purpose.
    //
    // `dry_run=true` computes the exact same report and NEVER calls
    // remove_directory_with_retry or remove_worktree — every entry's
    // `action` says what a real pass WOULD do. `dry_run=false` actually
    // deletes: build/ via remove_directory_with_retry (5x
    // backoff), then, for an unchanged registered worktree, remove_worktree
    // (plain `git worktree remove`, unchanged — no second
    // deletion mechanism). A delete that still fails after retries is
    // logged in that entry's own `reason`, never silently swallowed —
    // every skip is logged with the reason.
    //
    // Never touches: repo_root's own main checkout, anything outside this
    // repo's own worktree-root slot (even if `git worktree list` somehow
    // lists something there — filtered out defensively, not just by
    // convention), or any worktree whose session is running.
    //
    // Sweeping the
    // build_root/<repo-slug>/ level: after the worktree
    // pass above, a SECOND, independent pass lists `build_root() /
    // repo_worktree_subdir_name(repo_root)`'s own immediate
    // subdirectories (each one a branch-slug) and reclaims any whose
    // name doesn't match the branch-slug (leaf directory name) of any
    // worktree — registered OR stray — just processed above: no worktree
    // references it anymore (its own worktree was fully removed by a
    // prior reap pass, or removed some other way entirely — e.g. `git
    // worktree remove` called directly, bypassing this module's own
    // remove_worktree). Reported as its own `ReapEntry` with `stray=true`
    // and `path` set to the CENTRAL directory itself (not a worktree
    // path — there is no checkout to report `checkout_bytes`/age for,
    // both stay 0); `session_id`/`session_status` stay empty (no session
    // ever owned a build directory, only a worktree). Same dry-run/real
    // split as everything else: dry-run reports `action="delete_build"`
    // and deletes nothing; a real pass removes the whole central
    // directory via remove_directory_with_retry, exactly like reaping
    // build/ underneath a live worktree.
    //
    // A FOURTH, unconditional check
    // — if shared_cargo_target_dir(repo_root) exists, it's reported as one
    // more `ReapEntry` with `action="informational"` (path + size only,
    // `session_id`/`checkout_bytes`/age all stay empty/0 same as the
    // stray-central-dir entries above). Unlike every other entry this
    // function produces, this one is NEVER acted on — dry_run or real
    // pass alike, the directory is only ever reported, never deleted
    // (shared_cargo_target_dir's own header comment: only the build-root
    // budget eviction deletes it automatically).
    //
    // Fails only if `git worktree list --porcelain` itself fails (e.g.
    // repo_root isn't a real git repo at all) — a real operator-facing
    // error, distinct from "found nothing to reap."
    //
    // A REGISTERED worktree (pass
    // one, `git worktree list --porcelain`) or a STRAY directory (pass
    // two, unregistered but sitting under this repo's own worktree-root
    // slot) whose own leaf name Kaarne itself never provisions —
    // is_canonical_session_build_dir_name's own `session-<12 hex>
    // [-verify]` shape, the SAME predicate the third pass (the stray-
    // central-build-dir sweep) already gated on —
    // used to reach the "unchanged checkout, no session row -- reap
    // it" branch just like any Kaarne-provisioned worktree, which is
    // wrong: a no-row, clean-checkout worktree is exactly what an older
    // or manually created (non-Kaarne) worktree looks like too. classify_
    // and_act's own entry point now checks this FIRST among its
    // name-based guards (after the hard reparse/outside-root and running-
    // session safety checks, ahead of the hardcoded protected-slug list),
    // for BOTH passes one and two, through the exact same is_canonical_
    // session_build_dir_name the third pass already calls — never a
    // second, drifted copy of the shape check. A non-canonical candidate
    // is reported action="skip", reason "non-canonical name -- not
    // Kaarne-provisioned, left for manual review," and is NEVER touched —
    // dry_run or real pass alike — unless `include_non_canonical` is
    // true.
    //
    // `include_non_canonical` (default false): the ONE escape hatch, and
    // only for the manually run CLI (`kaarne --reap-worktrees
    // --include-non-canonical`, AdminCli.cpp) — every other caller
    // (Server.cpp's own daily periodic tick) always passes false, since
    // Kaarne's automatic reaper may delete
    // ONLY what it itself provisioned. `true` restores the unrestricted
    // behavior for all three passes (registered, stray, and the stray-
    // central-build-dir sweep) at once — the caller explicitly opting back
    // into "reap everything else too," never a default.
    //
    // `live_guard` -- the LAST check
    // before every build-dir delete in all three passes (registered build/,
    // stray build/, orphan central build dir), dry run included so a
    // listing shows what a real pass would do. `session_lookup` stays the
    // cheap first filter (a snapshot); live_guard re-reads the rows and
    // checks on-disk age (see sweep_build_hold_reason). A held entry is
    // action "skip" with the hold reason. Default {} = off.
    [[nodiscard]] std::expected<ReapReport, Error> reap_worktrees(
        const std::filesystem::path& repo_root, const ReapSessionLookup& session_lookup, bool dry_run,
        bool include_non_canonical = false, double min_build_idle_hours = 0.0, const SweepLiveGuard& live_guard = {});

    // `min_build_idle_hours` on reap_worktrees above and `min_idle_
    // hours` on run_build_budget_tick below: build_reap_after_hours, the
    // "nothing reaped younger than 24 h" rule applied to the two
    // AUTOMATIC build deletions. A build dir whose newest regular file
    // (newest_file_mtime -- the LRU key the census already uses) was
    // written less than that many hours ago is KEPT: reap_worktrees skips
    // the whole entry (build/ and, for an unchanged checkout, the worktree
    // with it -- "skip" + an "idle Xh < Nh" reason) and the stray-central-
    // dir pass skips the dir; dry_run reports the same. 0 (the default) =
    // no age guard at all -- byte-identical to the behaviour before this
    // parameter existed, which is what the CLI and every other
    // caller keep. Only ever NARROWS what is deleted: it runs after every
    // existing guard (running, keep-list, non-canonical, reparse/outside-
    // root), never instead of one. An empty or missing build dir has no
    // recent write and is not held back by it.
    //
    // Returns the build dir's idle hours when it is YOUNGER than
    // `min_idle_hours` (i.e. must be kept), std::nullopt otherwise (guard
    // off, empty/missing dir, or old enough). Exposed for its own test.
    [[nodiscard]] std::optional<double> build_dir_idle_below(const std::filesystem::path& build_dir, double min_idle_hours);

    // The single-worktree mechanism — the ONE place
    // "delete build/, then the whole worktree if unchanged" actually
    // happens on disk. reap_worktrees above calls this for every
    // registered, not-running, non-stray candidate in a real pass rather
    // than duplicating the same two steps inline; Mcp::Server::
    // try_cleanup_worktree (ApiRoutes.cpp) — the mechanism behind the
    // four existing session-stop/kill/delete/cascade HTTP routes — calls
    // it too, so a repo-wide sweep and a single session's own stop path
    // can never again disagree about what "clean up this worktree" means
    // (they used to be two separate,
    // drifted implementations — try_cleanup_worktree never touched
    // build/ at all, which is a real part of why build dirs
    // leaked independent of the "unchanged worktree removed" rule
    // working correctly).
    //
    // Unlike reap_worktrees, this takes NO session_lookup: the caller
    // already knows the answer (try_cleanup_worktree is invoked exactly
    // when ITS OWN session is stopping/exiting/being deleted; reap_
    // worktrees itself already filtered to "not running" before calling
    // this). `base_commit` is the worktree's own recorded creation
    // commit if the caller has one (Server's in-process WorktreeInfo,
    // captured at create_worktree time — the MOST accurate answer,
    // available only to the process that created it) — pass "" to fall
    // back to resolving repo_root's current HEAD instead, the same
    // honest stand-in reap_worktrees' own repo-wide sweep uses when it
    // has no captured creation commit at all (a fresh CLI/periodic-tick
    // invocation, or any worktree this process didn't create).
    //
    // `force`: the operator/cascade said take this worktree down
    // regardless (Server::try_cleanup_worktree's own pre-existing
    // `force` parameter, e.g. a hard kill) — build/ is still deleted
    // first, but the whole worktree is then removed UNCONDITIONALLY via
    // remove_worktree, bypassing is_worktree_clean entirely. This is
    // deliberately NOT the same as the routine "changed checkouts stay"
    // policy: force is an explicit, already-authorized destructive
    // instruction from a caller that already decided data loss is
    // acceptable here, not a decision this function makes on its own.
    // `force=false` never removes a changed checkout, exactly like
    // reap_worktrees' own routine classification.
    //
    // "delete build/" here means "delete
    // whatever worktree_build_dir(worktree_path) resolves to right now"
    // — for a worktree already on the new scheme, that's the CENTRAL
    // directory (via the `<worktree_path>/build` junction's own
    // resolved target), whose contents+directory are removed via
    // remove_directory_with_retry same as always; the junction ENTRY
    // itself is unlinked ONLY if the worktree is going away too (see the
    // note below; a plain reparse-point removal,
    // see remove_worktree's own doc comment). For a worktree
    // still on the old plain scheme, worktree_build_dir resolves to that
    // real directory and this is exactly the original behavior,
    // unchanged.
    //
    // `<worktree_path>/build` is
    // unlinked ONLY when the worktree itself is removed (force, or
    // unchanged) -- and then first, before the central content is wiped. A
    // worktree that SURVIVES always keeps its junction (it used to be
    // stranded without one, and resume-in-place never re-provisions).
    // `keep_build_if_worktree_survives` (false = unchanged behaviour:
    // a stopped surviving worktree's central build CONTENT is still
    // reclaimed, through the intact junction) is the startup-reconcile
    // mode: the cleanliness verdict is taken FIRST, and a worktree that is
    // dirty/unmerged (or unverifiable) keeps BOTH its junction and its
    // central build dir untouched (`build_kept` = true).
    struct ReapOneOutcome
    {
        bool build_existed = false;
        bool build_removed = true; // vacuously true when build_existed is false -- nothing needed removing
        bool build_kept = false;   // true iff build_existed and keep_build_if_worktree_survives left it alone
        std::uint64_t build_bytes_freed = 0;
        bool clean = false; // the unchanged is_worktree_clean verdict -- not evaluated (stays false) when force=true
        bool worktree_removed = false;
        std::string remove_error; // non-empty iff a real remove_worktree attempt was made and failed
    };
    [[nodiscard]] ReapOneOutcome reap_one_worktree(
        const std::filesystem::path& repo_root, const std::filesystem::path& worktree_path, const std::string& base_commit, bool force,
        bool keep_build_if_worktree_survives = false);

    // Heal a missing/dangling
    // `<worktree_path>/build` junction of an EXISTING orchestrator worktree
    // without re-running the whole provisioning pass (the resume-in-place
    // path and the `build` tool's job submission both need exactly this and
    // nothing else). Applies ONLY to a directory strictly under
    // central_worktrees_root() (resolves_under, so `..`/reparse tricks can't
    // fool it) -- the primary checkout, or any path outside the worktrees
    // root, is `NotApplicable` and is never touched. `AlreadyPresent`: a
    // junction/link with a live target, or a real directory (old plain
    // scheme), sits at `<wt>/build` -- honest no-op. `Healed`: the central
    // directory was (re)created and, if needed, the junction re-made. A
    // junction/link, live or dangling, whose target is not the worktree's
    // central dir under the current build_root() (the roots moved by
    // configuration) is re-pointed: the link ENTRY is replaced
    // (never recursively, never through it), the old target is left as it is
    // and never re-created -- `Healed`.
    // `Failed`: `error` names `<wt>\build` and the central target.
    enum class BuildLinkHealStatus
    {
        NotApplicable,
        AlreadyPresent,
        Healed,
        Failed,
    };
    struct BuildLinkHealResult
    {
        BuildLinkHealStatus status = BuildLinkHealStatus::NotApplicable;
        std::filesystem::path link_path;      // <worktree>/build
        std::filesystem::path central_target; // the dir the link names after the heal
        std::string error;                    // non-empty iff status == Failed
    };
    [[nodiscard]] BuildLinkHealResult ensure_worktree_build_link_if_provisioned(const std::filesystem::path& worktree_path);

    // Renders a ReapReport as a human-readable table (path, session, status,
    // age, checkout bytes, build bytes, action, reason) — one line per
    // entry, byte counts in MB (2 decimal places, the same granularity
    // the census table uses), plus a summary line with the
    // totals (build dirs deleted, bytes freed, worktrees removed) and
    // whether this was a dry run. Shared by the admin CLI (prints it to
    // stdout) and its own test (asserts on the returned string directly,
    // no stdout capture needed).
    [[nodiscard]] std::string format_reap_report_table(const ReapReport& report);

    // ======================================================================
    // The
    // session-AGE reaper. reap_worktrees above only ever removes an
    // UNCHANGED checkout (is_worktree_clean against the main checkout's
    // current HEAD), so a session whose branch carries commits -- every
    // Implementer/Verifier worktree, merged or not -- is kept forever, and
    // its daily tick sleeps 24h before its first pass (a daemon that
    // restarts more often than that never runs it at all). This is the
    // second, deliberately narrower policy: a worktree
    // whose OWNING session rows are ALL terminal (exited/killed) for more
    // than `older_than_hours`, none of them with a still-alive os_pid, is
    // removed with `git worktree remove --force` (remove_worktree) -- its
    // BRANCH is never touched, so committed work stays recoverable from
    // the main repo -- and then its exact central build dir is removed.
    //
    // Storage-independent like the rest of this file: the caller maps its
    // own agent_session rows into SessionAgeRecord (defined above, next to
    // SweepLiveGuard, which shares it).
    // ======================================================================

    // The git a READ-ONLY
    // census may still spend: one `git status` per aged, canonically named,
    // owned worktree is the only per-tree git of a dry-run pass. A
    // candidate the budget cannot pay for is NOT examined: state "skip",
    // SessionAgeReapEntry::not_examined, counted in
    // SessionAgeReapReport::not_examined -- never silently dropped.
    struct GitStatusBudget
    {
        std::uint64_t max_spawns = 0;        // `git status` spawns this budget pays for
        std::uint64_t used = 0;
        bool time_exhausted = false;         // set the first time out_of_time() answered true
        std::function<bool()> out_of_time;   // empty = no time bound; a test injects it (no clock in a test)

        [[nodiscard]] bool time_is_up()
        {
            time_exhausted = time_exhausted || (out_of_time && out_of_time());
            return time_exhausted;
        }
        // true = the caller may spawn ONE git process (and has paid for it).
        [[nodiscard]] bool try_take()
        {
            if (time_is_up() || used >= max_spawns)
            {
                return false;
            }
            ++used;
            return true;
        }
    };

    struct SessionAgeReapOptions
    {
        // nullptr = unbounded (the real reaper and the CLI). The read-only census passes one.
        GitStatusBudget* git_status_budget = nullptr;
        // > 0 required (reap_terminal_session_worktrees refuses <= 0: the
        // "0 = off" setting value is the CALLER's decision not to call).
        double older_than_hours = 24.0;
        bool dry_run = true;
        // Default false: a checkout with uncommitted work (tracked edits
        // or untracked files outside the provisioning manifest/build) is
        // skipped -- `--force` would destroy exactly the one kind of work
        // the preserved branch does NOT hold. Owner-run CLI opt-in only.
        bool include_dirty = false;
        // Walk checkout + build dir sizes of REAPABLE entries (live/young/
        // skipped entries are never walked). The read-only census tool
        // passes false by default and fills build bytes from census.json.
        bool measure_sizes = true;
        // nullopt = std::chrono::system_clock::now() -- a test seam.
        std::optional<std::chrono::system_clock::time_point> now;
        // Empty = is_local_pid_alive -- a test seam (a fabricated pid must
        // never be probed against the real process table in a test).
        std::function<bool(std::int64_t)> pid_alive;
        // Real pass only, optional: re-read the session rows right before
        // each deletion so a session resumed between the snapshot and
        // the delete is never reaped. nullopt return = re-read failed ->
        // that entry is skipped (never "assume still reapable").
        std::function<std::optional<std::vector<SessionAgeRecord>>()> refresh_records;
        // Optional cooperative stop (the daemon's shutdown stop_token):
        // checked before every real deletion; once true, every remaining
        // candidate is reported "skip" and nothing more is deleted.
        std::function<bool()> should_stop;

        // OFF by default. A worktree under the configured worktree root that
        // NO agent_session row owns (the hand-made fail-before / base trees a
        // Verifier creates with `git worktree_create` and never removes) is
        // normally "skip -- not Kaarne's to reap". With include_unowned it is
        // reaped -- worktree (branch KEPT) AND its central build dir -- when
        // ALL of these hold, otherwise it stays with the reason named:
        //   * under the configured worktree root, not a reparse point, not
        //     the main checkout, not on the hard-coded keep-list;
        //   * no session row's working_dir is the tree or lies inside it;
        //   * idle for >= unowned_older_than_days (the youngest of: the
        //     checkout dir, the git admin dir's HEAD / logs/HEAD, and the
        //     build dir's newest top-level entry);
        //   * `git status --porcelain` is empty (or include_dirty);
        //   * a detached HEAD is reachable from some ref (else its commits
        //     would be lost);
        //   * no process has its cwd, image or command line inside the
        //     worktree or its build dir (dir_in_use; unknown => kept);
        //   * the build link, if any, points at its own central build dir.
        // The sweep ALSO lists build_root()/<repo-slug>/ and reaps an ORPHAN
        // build dir (no worktree of that name exists or is registered, no
        // session row, not the primary "-main" dir, not on the keep-list,
        // idle >= the same threshold, nothing running in it).
        bool include_unowned = false;
        double unowned_older_than_days = 7.0; // > 0 required when include_unowned
        // Empty = the real process probe (Platform::snapshot_processes +
        // process_current_directory). Returns "" when nothing works inside
        // either directory, a short description when something does, and
        // nullopt when it could not tell (the entry is then kept). Tests inject
        // it: a fabricated state must never depend on the real process table.
        std::function<std::optional<std::string>(const std::filesystem::path& worktree, const std::filesystem::path& build_dir)> dir_in_use;

        // Also list every branch under kaarne/ with its record state
        // (SessionAgeReapReport::branches). Report only: nothing in this function can delete a branch.
        bool list_branches = false;
        // Optional, list_branches only: does a gate attestation name this commit? Empty = attestations unknown to this caller,
        // and a branch then counts as having a record only through a session row. Keeps this file storage-independent.
        std::function<bool(const std::string& sha)> commit_attested;
    };

    // One branch of SessionAgeReapOptions::list_branches. `record` is "session" (a registered worktree on this branch has an
    // owning session row), "attestation" (commit_attested said yes) or "none". "none" is reported, never acted on.
    struct ReapBranchEntry
    {
        std::string name;
        std::string sha;
        std::filesystem::path worktree_path; // empty = no worktree has it checked out
        std::string record;
    };

    struct SessionAgeReapEntry
    {
        std::filesystem::path worktree_path;
        std::filesystem::path build_dir; // the exact derived central build dir; empty when none could be derived safely
        std::string branch;              // "" = detached HEAD
        std::vector<std::string> session_ids;
        // "live" | "young" | "skip" | "reapable" (dry run: WOULD be
        // reaped) | "reaped" | "failed" (real pass only).
        std::string state;
        std::string reason;
        double terminal_age_hours = -1.0; // < 0 = not terminal / unknown
        std::optional<std::uint64_t> checkout_bytes;
        std::optional<std::uint64_t> build_bytes;
        std::uint64_t bytes_freed = 0;
        bool worktree_removed = false;
        bool build_dir_removed = false;
        bool branch_preserved = false;
        // No agent_session row owns this exact worktree path
        // (set whenever the ownership lookup found none, whatever the
        // include_unowned setting; false for an entry skipped earlier as
        // outside the root / missing).
        bool unowned = false;
        // Not under this repo's configured worktree-root slot
        // (a sub-repo registration, a foreign path) -- never counted in the
        // census totals.
        bool outside_root = false;
        // Unowned entries only: days idle by the include_unowned age rule;
        // < 0 = not computed.
        double idle_days = -1.0;
        // state "skip" because the census git budget ran out before this tree's `git status`
        // (SessionAgeReapOptions::git_status_budget): aged and canonical, uncommitted work unknown.
        bool not_examined = false;
    };

    // One build_root()/<repo-slug>/<name> directory with no
    // worktree of that name (include_unowned passes only).
    struct OrphanBuildEntry
    {
        std::filesystem::path build_dir;
        std::string state; // "live" | "young" | "skip" | "reapable" | "reaped" | "failed"
        std::string reason;
        double idle_days = -1.0;
        std::optional<std::uint64_t> bytes;
        std::uint64_t bytes_freed = 0;
    };

    struct SessionAgeReapReport
    {
        std::filesystem::path repo_root;
        std::vector<SessionAgeReapEntry> entries;
        bool dry_run = true;
        double older_than_hours = 0.0;
        int live = 0;
        int young = 0;
        int skipped = 0;
        // The subset of `skipped` whose
        // directory no longer exists -- a prunable git registration
        // (`git worktree prune` clears it), classified before any git call.
        int missing = 0;
        int reapable = 0; // candidates found (dry run and real pass alike)
        int reaped = 0;   // real pass only
        int failed = 0;   // real pass only
        std::uint64_t bytes_freed = 0;
        // Sum of the measured checkout+build bytes of every reapable/
        // reaped/failed candidate (0 when measure_sizes is false).
        std::uint64_t reapable_bytes = 0;
        // `outside_root`: the subset of `skipped` that is not
        // under the configured worktree root (a census counts entries
        // MINUS these). `unowned`: entries no session row owns (in-root,
        // directory present), whatever their state; `unowned_reapable` the
        // subset in state reapable/reaped/failed (include_unowned only).
        int outside_root = 0;
        int unowned = 0;
        int unowned_reapable = 0;
        // The subset of `skipped` the git budget never reached (SessionAgeReapEntry::not_examined);
        // `sizes_not_measured`: reapable entries whose checkout/build walk was left out after the time bound.
        int not_examined = 0;
        int sizes_not_measured = 0;
        // include_unowned echo + the orphan build-dir pass.
        bool include_unowned = false;
        double unowned_older_than_days = 0.0;
        std::vector<OrphanBuildEntry> orphans;
        int orphans_reapable = 0; // dry run and real pass alike
        int orphans_reaped = 0;
        int orphans_failed = 0;
        // list_branches echo. `branches_error` non-empty = the listing failed; the worktree pass above still stands.
        bool branches_listed = false;
        std::string branches_error;
        std::vector<ReapBranchEntry> branches;
        int branches_new_prefix = 0;
        int branches_without_record = 0;
    };

    // true unless `pid` is confirmed gone -- conservative on any doubt
    // (OpenProcess refused for a reason other than "no such process" is
    // reported alive, never "gone"). A reused pid reads as alive: the
    // reaper then merely skips, the safe direction.
    [[nodiscard]] bool is_local_pid_alive(std::int64_t pid);

    // Parses a storage timestamp ("YYYY-MM-DD HH:MM:SS", optionally with a
    // 'T' separator and/or a trailing 'Z' / fractional seconds) as UTC.
    // nullopt on anything else -- never a guessed time.
    [[nodiscard]] std::optional<std::chrono::system_clock::time_point> parse_storage_utc_timestamp(std::string_view text);

    // The exact central build dir the reaper may delete for
    // `worktree_path`: build_root()/<repo-slug>/<leaf> (the same
    // derivation worktree_build_dir falls back to), returned ONLY if it is
    // provably Kaarne's own per-session build dir -- exactly two levels
    // below build_root(), first level never "evidence" and never
    // dot-prefixed (".gate-lock"), leaf equal to the worktree's own leaf
    // and canonical (session-<12 hex>[-verify]), resolving under
    // build_root() and not itself a reparse point. Empty path otherwise.
    [[nodiscard]] std::filesystem::path session_reap_build_dir(const std::filesystem::path& worktree_path);

    // The same derivation and safety
    // shape as session_reap_build_dir, but for a worktree of ANY leaf name
    // (hand-made trees: t5-s2, ver-ea15-base-repro): exactly two levels
    // below build_root(), first level never "evidence" / dot-prefixed,
    // second level never dot-prefixed, never the primary checkout's
    // "<repo>-main" dir, never on the hard-coded keep-list, not a reparse
    // point, resolving under build_root(). Empty path otherwise.
    [[nodiscard]] std::filesystem::path unowned_reap_build_dir(const std::filesystem::path& worktree_path);

    // Classifies (and, when !options.dry_run, reaps) every git-registered
    // linked worktree of `repo_root`. Never touches the main checkout, a
    // worktree outside central_worktrees_root()/<repo-slug>, a worktree no
    // session row owns (exact normalized working_dir match), a live one,
    // a young one, a protected/non-canonical/detached one, a dirty one
    // (unless include_dirty), or any directory other than that worktree
    // and its exact session_reap_build_dir. Fails only if `git worktree
    // list` itself fails or older_than_hours <= 0.
    [[nodiscard]] std::expected<SessionAgeReapReport, Error> reap_terminal_session_worktrees(
        const std::filesystem::path& repo_root, const std::vector<SessionAgeRecord>& records, const SessionAgeReapOptions& options);

    // One line per entry (state, age, sizes, path, sessions, reason) plus
    // a totals line -- the CLI's printed table.
    [[nodiscard]] std::string format_session_age_reap_table(const SessionAgeReapReport& report);

    // ----- The LIST-DRIVEN branch deleter -------------------------------
    // Takes a FILE of confirmed refs, one "<40-hex sha> refs/heads/<name>" per line (blank lines and lines starting with '#'
    // are ignored), and deletes a ref ONLY when ALL of these hold at the moment it runs:
    //   * the ref exists and still points at exactly the listed sha;
    //   * no worktree has it checked out;
    //   * it is RECORDED: `is_recorded(ref, sha)` says yes (empty = nothing is recorded, so nothing is deleted);
    //   * it is MERGED: the sha is reachable from `merged_into` (default HEAD of repo_root, i.e. the primary's main).
    // The delete itself is `git update-ref -d <ref> <sha>`: a compare-and-delete, so a ref that moved between the check and
    // the delete is not deleted either. Every other line is KEPT and reported with its reason. It NEVER selects by prefix:
    // a ref that is not in the file is never touched, whatever its name.
    // A malformed line (not "<40-hex> refs/heads/<name>", a bad ref name, a ref named twice) makes the whole file
    // refused: every malformed line is reported and NOTHING else is done (no git call, no delete).
    // Not run by any code path of its own: only a deliberate manual step through `--reap-worktrees --delete-listed-branches`.
    struct ListedBranchDeleteOptions
    {
        bool dry_run = true;
        std::string merged_into = "HEAD";
        std::function<bool(const std::string& ref, const std::string& sha)> is_recorded;
    };

    struct ListedBranchDeleteEntry
    {
        std::size_t line_number = 0; // 1-based line of the file
        std::string sha;             // as listed, lowercased; "" for a malformed line
        std::string ref;             // as listed; "" for a malformed line
        // "deleted" | "would-delete" (dry run) | "kept" | "malformed" | "failed" (update-ref refused) | "not-processed"
        std::string outcome;
        std::string reason;
    };

    struct ListedBranchDeleteReport
    {
        std::filesystem::path repo_root;
        std::filesystem::path list_file;
        bool dry_run = true;
        bool refused = false; // the file had a malformed line: nothing was done
        std::string merged_into;
        std::string merged_into_sha;
        std::vector<ListedBranchDeleteEntry> entries;
        int deleted = 0;
        int would_delete = 0;
        int kept = 0;
        int malformed = 0;
        int failed = 0;
    };

    // Error only when the file cannot be read, `merged_into` does not resolve, or a read-only git listing fails (then
    // nothing was deleted). A malformed file is NOT an error: report.refused, every malformed line named.
    [[nodiscard]] std::expected<ListedBranchDeleteReport, Error> delete_listed_branches(
        const std::filesystem::path& repo_root, const std::filesystem::path& list_file, const ListedBranchDeleteOptions& options);

    // One line per entry (line | outcome | ref | sha | reason) plus a totals line -- the CLI's printed report.
    [[nodiscard]] std::string format_listed_branch_delete_report(const ListedBranchDeleteReport& report);

    // The state word the
    // /api/agent-sessions/worktrees route serves per row, worked out with the
    // reaper's OWN session-age rule (the same classifier, not a copy) and the
    // reaper's name/branch/build-dir guards -- but with no git spawn: the route
    // already ran its (cached) clean check and passes the result in.
    // The rows of the index are the session records keyed by normalized
    // working_dir, built ONCE per request so a thousand rows never rescan every
    // session row.
    using SessionAgeIndex = std::unordered_map<std::string, std::vector<SessionAgeRecord>>;
    [[nodiscard]] SessionAgeIndex index_session_age_records_by_working_dir(const std::vector<SessionAgeRecord>& records);

    struct BoardWorktreeState
    {
        // "live" | "young" | "skip" | "reapable" -- the words of SessionAgeReapEntry::state.
        std::string state;
        std::string reason;
        std::vector<std::string> session_ids;
        double terminal_age_hours = -1.0; // < 0 = no owning session is terminal (live / no session / unknown)
    };

    // `clean` = no uncommitted work (is_worktree_clean; false also when it could not be told). `pid_alive` empty =
    // is_local_pid_alive; `now` nullopt = system_clock::now().
    [[nodiscard]] BoardWorktreeState classify_worktree_for_board(
        const std::filesystem::path& worktree_path, std::string_view branch, bool clean, const SessionAgeIndex& index,
        double older_than_hours, std::optional<std::chrono::system_clock::time_point> now = std::nullopt,
        const std::function<bool(std::int64_t)>& pid_alive = {});

    // ======================================================================
    // The
    // quick-chat / no-repo SCRATCH directory sweep. Every quick-chat, Ask-AI
    // and no-repo launch provisions a bare per-session directory under
    // central_quick_chat_root() (ensure_quick_chat_scratch_dir, `.mcp.json` +
    // daemon sidecar, no git checkout). Neither session deletion nor the
    // worktree reapers ever removed one (they only enumerate worktrees under
    // central_worktrees_root()), so ~1,485 accumulated on one machine.
    //
    // sweep_quick_chat_scratch is a PURE function of (root, session rows,
    // now, options): no DB, no env, no config, no globals -- a test drives it
    // with a fake root, injected clock and injected pid probe. Policy, per
    // DIRECT child of `root` named exactly `session-<12 hex>` (anything else
    // is "skip", never deleted):
    //   * a child that is not a plain directory, or is a reparse point, is
    //     skipped; a child CONTAINING any reparse point (bounded walk) is
    //     skipped -- nothing is ever followed or unlinked through a link;
    //   * rows owning it = rows whose working_dir equals it or lies under it
    //     (normalized, case-folded on Windows);
    //   * any owning row not exited/killed (running, or any unrecognised
    //     status) => "live", kept; any owning row whose os_pid is alive
    //     (is_local_pid_alive) => "live", kept -- even an exited/killed row;
    //   * all owning rows terminal: newest closed_at (updated_at fallback)
    //     unparseable => "skip", kept; younger than older_than_days =>
    //     "young", kept; otherwise => "reapable";
    //   * NO owning row => "reapable" only when the directory's own mtime is
    //     at least missing_row_grace_hours old (the window between
    //     ensure_quick_chat_scratch_dir and the launch's row insert must not
    //     be swept); younger => "young".
    // Root safety (returns Error, deletes nothing): empty root, a root with
    // no leaf name (drive/filesystem root), a root equal to
    // options.profile_dir (the callers pass USERPROFILE/HOME -- the sweep
    // itself reads no env) or an ANCESTOR of it, or a root that is itself a
    // reparse point. A missing root is a valid empty report.
    // A real pass (dry_run=false) re-reads the rows before EVERY delete via
    // refresh_records (failed re-read => that entry skipped) and honours
    // should_stop.
    // ======================================================================
    struct QuickChatScratchSweepOptions
    {
        double older_than_days = 7.0; // >= 0; 0 = every fully-terminal dir is old enough
        bool dry_run = true;
        double missing_row_grace_hours = 1.0; // >= 0
        // Non-empty: only this exact child of root is considered (the session
        // DELETE route's single-dir mode); anything else is not even listed.
        std::filesystem::path only_dir;
        // The user's profile/home directory (empty = no such check); a root
        // equal to it, or containing it, is refused.
        std::filesystem::path profile_dir;
        std::optional<std::chrono::system_clock::time_point> now; // nullopt = system_clock::now()
        std::function<bool(std::int64_t)> pid_alive;              // empty = is_local_pid_alive
        std::function<std::optional<std::vector<SessionAgeRecord>>()> refresh_records;
        std::function<bool()> should_stop;
    };

    struct QuickChatScratchEntry
    {
        std::filesystem::path path;
        // "live" | "young" | "skip" | "reapable" (dry run: WOULD go) |
        // "reaped" | "failed" (real pass only).
        std::string state;
        std::string reason;
        double age_days = -1.0; // < 0 = unknown / not terminal
        std::vector<std::string> session_ids;
        bool had_session_row = false;
    };

    struct QuickChatScratchReport
    {
        std::filesystem::path root;
        bool dry_run = true;
        double older_than_days = 0.0;
        std::vector<QuickChatScratchEntry> entries;
        int live = 0;
        int young = 0;
        int skipped = 0;
        int reapable = 0; // dry run and real pass alike (candidates found)
        int reaped = 0;   // real pass only
        int failed = 0;   // real pass only
    };

    // USERPROFILE (Windows) / HOME -- the value callers put in
    // QuickChatScratchSweepOptions::profile_dir. Empty when unset.
    [[nodiscard]] std::filesystem::path quick_chat_sweep_profile_dir();

    // true iff `dir` is a strict DIRECT child of `root` (lexically, after
    // normalization) whose leaf is exactly `session-<12 lowercase hex>`.
    // The one name/shape gate both the sweep and the DELETE route use.
    [[nodiscard]] bool is_quick_chat_scratch_child(const std::filesystem::path& root, const std::filesystem::path& dir);

    [[nodiscard]] std::expected<QuickChatScratchReport, Error> sweep_quick_chat_scratch(
        const std::filesystem::path& root, const std::vector<SessionAgeRecord>& records, const QuickChatScratchSweepOptions& options);

    // One line per entry (state, age, path, sessions, reason) plus totals.
    [[nodiscard]] std::string format_quick_chat_scratch_table(const QuickChatScratchReport& report);

    // ======================================================================
    // The build-root disk BUDGET: unlike reap_worktrees above (repo-
    // scoped, session-driven, "is this worktree's checkout still needed")
    // this is build_root()-WIDE and disk-pressure-driven ("we're over
    // budget, evict the coldest build dirs until we're not"), covering
    // BOTH per-worktree CMake build dirs AND the shared cargo-target dir
    // reap_worktrees' own census only ever reports informationally
    // (shared_cargo_target_dir's own header comment: "never reaped
    // automatically" by reap_worktrees -- the budget is the one
    // automatic policy that covers it). The two censuses are independent and may both run:
    // reap_worktrees decides "is this checkout/build dir still owned by
    // something," this decides "are we over our disk budget, and if so,
    // which of the still-owned build dirs is coldest."
    //
    // NEVER MID-BUILD, two guards, both re-checked immediately before any
    // real deletion (never trusted stale from an earlier census call):
    //   (a) lock-file guard -- the builder's OWN exclusive lock file
    //       (cargo `<target>/{debug,release}/.cargo-lock`, ninja
    //       `<build>/.ninja_lock`) is opened with NO sharing (Win32
    //       CreateFileW dwShareMode=0 / POSIX flock(LOCK_EX|LOCK_NB)) and
    //       closed immediately on success; failure to open means some
    //       OTHER process already holds it exclusively, i.e. a builder is
    //       active RIGHT NOW (covers a build Kaarne itself never spawned --
    //       a developer's own IDE/terminal session). A MISSING lock file
    //       means no build has ever run there, not a guard failure --
    //       lock_file_is_held returns false for it, same as an
    //       uncontended lock.
    //   (b) running-session guard -- any_running_session_for_working_dir
    //       (a CMake build dir's own worktree) / any_running_session_
    //       under_dir (a cargo target dir's whole repo -- shared across
    //       every worktree of that repo, so ANY of them building is
    //       reason enough to leave it alone) against the SAME
    //       ReapSessionRecord snapshot reap_worktrees' own callers
    //       already build.
    // A candidate failing EITHER guard, or marked exempt (the primary
    // checkout's own central build dir -- write_build_presets_for_
    // checkout's `<repo-slug>-main` naming convention -- or a path that
    // fails to resolve strictly under build_root() at all, the defensive
    // check an API route accepting a client-supplied path relies on) is
    // never evicted, auto mode or manual.
    enum class BuildDirKind
    {
        Cmake, // build_root()/<repo-slug>/<branch-slug> -- one worktree's own build dir
        Cargo, // build_root()/cargo-target-<repo-slug> -- shared across every worktree of that repo
    };

    // "cmake" | "cargo" -- the exact token the board/log line/table uses.
    [[nodiscard]] std::string build_dir_kind_label(BuildDirKind kind);

    // A short,
    // hand-maintained list of `session-<slug>` build dirs
    // specifically marked to keep regardless of age or LRU order (a held
    // fork branch, a fork-clone-plus-provenance pair, a read-only sccache
    // source) -- the ONE list: packaging/windows/reap-build-dirs.ps1 keeps no
    // copy, it parses this function's body from Worktree.cpp at run time
    // (its self-test fails on drift), and the
    // reclaim pass (ReclaimTick.cpp protected_slug_of) also
    // protects every `-<suffix>` sibling of a listed slug. Checked as an
    // extra BuildDirKind::Cmake exemption in build_budget_candidate_from_
    // cached/probe_build_budget_candidate, alongside the pre-existing
    // "-main"/outside-build_root() exemptions -- never bypasses either of
    // those, only adds to them. `slug` is the build dir's own leaf name
    // (e.g. "session-<12 hex>"), not a full path.
    [[nodiscard]] bool is_hardcoded_protected_build_dir_slug(const std::string& slug);

    // The canonical shape a `session-<slug>` central build dir's own leaf
    // name must have before ANY reap pass is allowed to even consider it:
    // `^session-[0-9a-f]{12}(-verify)?$`, the EXACT pattern packaging/
    // windows/reap-build-dirs.ps1's own `$SessionDirPattern` requires (see
    // that script's own comment a few lines above its definition: a name
    // failing this shape is a "real, non-canonical evidence/scratch dir"
    // -- never sized recursively, never touched, by either side). Reused
    // by reap_worktrees' own third-pass stray-central-build-dir sweep
    // (Worktree.cpp) as one of four guards a candidate must clear before
    // it can be reaped for real -- see that sweep's own comment for the
    // other three. `slug` is the build dir's own leaf name, not a full
    // path, same convention as is_hardcoded_protected_build_dir_slug
    // above.
    //
    // ALSO reused (never a second, drifted shape check) by
    // reap_worktrees' own classify_and_act, gating BOTH the registered-
    // worktree pass and the stray-directory pass (a REGISTERED git
    // worktree or an unregistered STRAY directory alike, not just the
    // third-pass sweep above), and by build_budget_candidate_from_cached
    // (the automatic budget-eviction candidate list) for
    // BuildDirKind::Cmake candidates -- see reap_worktrees' and that
    // function's own declaration comments for exactly how each uses it.
    [[nodiscard]] bool is_canonical_session_build_dir_name(const std::string& slug);

    // Exposed as its own test seam (a test holds the lock
    // file open exclusively itself and asserts this returns true, then
    // releases it and asserts false) rather than only reachable through a
    // full candidate probe. `lock_path` not existing at all is NOT held
    // (see this file's own header comment above on why a missing lock
    // file is routine, not a guard failure).
    [[nodiscard]] bool lock_file_is_held(const std::filesystem::path& lock_path);

    // `<build_dir>/.ninja_lock` -- the one lock file a CMake+Ninja build
    // takes for its own binaryDir.
    [[nodiscard]] bool cmake_build_lock_held(const std::filesystem::path& build_dir);

    // `<cargo_target_dir>/debug/.cargo-lock` OR `.../release/.cargo-lock`
    // -- held if EITHER is (a shared cargo-target dir can have both a
    // debug and a release build active, or have used only one so far).
    [[nodiscard]] bool cargo_target_lock_held(const std::filesystem::path& cargo_target_dir);

    // any_running_session_for_working_dir's own sibling
    // for a directory that isn't one single worktree's own working_dir
    // but a whole SUBTREE of them (the shared cargo-target dir is shared
    // by every worktree of one repo, `central_worktrees_root()/<repo-
    // slug>/*`): true iff any RUNNING record's own (normalized) working_dir
    // equals `dir_prefix` or lands strictly under it (a real '/'
    // boundary, never a bare string-prefix match -- the same "…/kaarne_repo
    // _other must never match …/kaarne_repo" defensiveness reap_worktrees'
    // own registered-worktree loop already applies).
    [[nodiscard]] bool any_running_session_under_dir(
        const std::vector<ReapSessionRecord>& records, const std::filesystem::path& dir_prefix);

    // Computes the newest (most recent) last-write time of
    // any REGULAR file anywhere under `dir` (recursive, never following a
    // reparse point it walks INTO -- same recursive_directory_iterator
    // default worktree_disk_usage_bytes already relies on) -- the LRU
    // ordering key: the last-write
    // mtime of the newest file inside, not the dir's own mtime. Best-effort,
    // same tolerance as worktree_disk_usage_bytes: an unstat-able file is
    // skipped, never thrown. Returns std::filesystem::file_time_type::min()
    // for an empty or nonexistent directory -- the oldest possible value,
    // so an empty candidate sorts first for eviction, never hides at the
    // back of the LRU order by accident.
    [[nodiscard]] std::filesystem::file_time_type newest_file_mtime(const std::filesystem::path& dir);

    // One row of the build-budget census -- see this section's own header
    // comment for the guard semantics `lock_held`/`running_session`/
    // `exempt` each encode. `eligible()` is the ONE place "is this safe
    // to evict" is computed, so census/plan/execute (below) can never
    // drift into checking the three flags in a different combination.
    struct BuildBudgetCandidate
    {
        std::filesystem::path path;
        BuildDirKind kind = BuildDirKind::Cmake;
        std::uint64_t size_bytes = 0;
        std::filesystem::file_time_type last_write{};
        bool lock_held = false;
        bool running_session = false;
        bool exempt = false;
        std::string reason; // human-readable: why guarded/exempt, or "eligible"

        [[nodiscard]] bool eligible() const { return !lock_held && !running_session && !exempt; }
    };

    // Probes ONE candidate directory fresh against disk and
    // `session_records`: size (worktree_disk_usage_bytes), LRU key
    // (newest_file_mtime), both guards, and the exemption check --
    // `kind==Cmake`: exempt iff `path`'s own leaf name equals
    // `<path's parent's leaf name>-main` (write_build_presets_for_
    // checkout's own default-slug convention for the primary checkout's
    // central build dir) OR `path` fails to resolve strictly under
    // build_root() (resolves_under) -- the defensive half, for a caller
    // (the reap API route) that only has a client-supplied path in hand.
    // `kind==Cargo` is never exempt on the first ground (a shared cargo-
    // target dir has no "-main" analogue) but IS still checked against
    // the second. This is the ONE place a candidate's guard/exempt state
    // is computed -- census_build_budget below and reap_one_build_
    // candidate below (which re-probes immediately before deleting,
    // never trusting a cached census) both call this, never duplicating
    // the logic.
    //
    // `kind==Cmake` is ALSO exempt (reason "non-canonical name -- not
    // Kaarne-provisioned, left for manual review") when `path`'s own leaf
    // name fails is_canonical_session_build_dir_name (its own
    // `session-<12 hex>[-verify]` shape) and isn't the "-main" primary
    // checkout dir already covered above -- the automatic tick may
    // only ever evict what Kaarne itself provisioned, exactly the same
    // rule reap_worktrees' own classify_and_act and stray-central-dir
    // sweep enforce. No override flag here (unlike reap_worktrees'
    // `include_non_canonical`) -- `reap_mode="manual"` is already this
    // mechanism's own owner-controlled escape hatch.
    [[nodiscard]] BuildBudgetCandidate probe_build_budget_candidate(
        const std::filesystem::path& path, BuildDirKind kind, const std::vector<ReapSessionRecord>& session_records);

    struct BuildBudgetCensus
    {
        std::vector<BuildBudgetCandidate> candidates;
        std::uint64_t total_bytes = 0; // sum of every candidate's size_bytes -- build_root()'s own total used bytes
    };

    // Walks build_root() ONE level deep: an immediate
    // child directory named `cargo-target-*` is one Cargo candidate;
    // every OTHER immediate child is a repo-slug container whose OWN
    // immediate children (one level deeper) are Cmake candidates (one per
    // worktree/primary-checkout build dir) -- the exact layout create_
    // worktree/write_build_presets_for_checkout/shared_cargo_target_dir
    // already establish (`build_root()/<repo-slug>/<branch-slug>` and
    // `build_root()/cargo-target-<repo-slug>` as siblings). Missing
    // build_root() entirely is not an error -- an empty census, same
    // "routine, not exceptional" tolerance as load_roots_config's own
    // missing-file case.
    [[nodiscard]] BuildBudgetCensus census_build_budget(const std::vector<ReapSessionRecord>& session_records);

    // The
    // build root's LITTER: immediate children that no Kaarne code path
    // provisions as a build dir, i.e. the scratch a test or a hand-made
    // session left directly under build_root(). Once, 1098 empty
    // `<brand>_scratch_git_repo_guard-hook-launch-<Role>_<pid>` directories
    // (the guard-hook launch test ran without private roots, so create_worktree minted build_root()/<repo dir name> on
    // the REAL root) sat there unseen because census_build_budget treats
    // every immediate child as a repo-slug container. Name-based and
    // deliberately narrow: `kaarne_*` (test fixtures: kaarne_scratch_*,
    // kaarne_test_*, kaarne_<tag>_<pid>...), `kr_<pid>` (a test run's private
    // TEMP root), `scratch`, and `session-<id>-env` / `session-<id>-scratch`.
    // No production directory under build_root() starts with `kaarne_` or
    // `kr_` (repo-slug containers are repo directory names, cargo targets
    // are `cargo-target-*`, the rest are jobs/ tmp/ evidence/ .gate-lock...).
    [[nodiscard]] bool is_build_root_litter_name(std::string_view name);

    struct BuildRootLitter
    {
        std::uint64_t entries = 0;   // immediate children of the root seen (capped by max_entries)
        std::uint64_t count = 0;     // litter directories/files among them
        std::uint64_t bytes = 0;     // bytes under the litter, counted within the walk budget
        bool truncated = false;      // the entry or walk cap was hit -- count/bytes are lower bounds
        std::vector<std::string> sample; // up to 5 litter names, sorted
    };

    // Read-only and bounded: one directory_iterator pass over `root`'s
    // immediate children (at most `max_entries`), then a size walk of the
    // litter entries that stops after `max_walk_nodes` filesystem nodes in
    // total (symlinks are never followed). Missing root -> all zero.
    [[nodiscard]] BuildRootLitter scan_build_root_litter(
        const std::filesystem::path& root, std::size_t max_entries = 20000, std::size_t max_walk_nodes = 20000);

    // The "current used bytes" figure `kaarne --show-roots`
    // prints: the SAME layout census_build_budget walks, but size-only
    // (no LRU mtime walk, no guard probing against any session records)
    // -- a lighter, quicker number for a command meant to answer "what
    // would any shell resolve" at a glance, not the fuller per-candidate
    // work `--list-build-candidates`'s own real census already does.
    [[nodiscard]] std::uint64_t build_root_used_bytes();

    // ---------------------------------------------------------------
    // The background
    // build-census refresher. census_build_budget/probe_build_budget_
    // candidate above still exist (kaarne --list-build-candidates' own
    // on-demand dry run keeps using them) but the worktrees-board route
    // and the auto-reap tick no longer call them on every request/
    // tick: a daemon-owned thread (Server::run_periodic_build_census_
    // refresh, pattern: Server.cpp's own run_periodic_worktree_reap — own
    // thread, stop-aware, never dispatch_mutex_) walks build_root() ONCE
    // per configured interval and persists the result; the route/reap
    // tick just read what it last wrote. See RootsConfig.hpp's own
    // "census_interval_seconds"/"census_pause_during_gate" section for the
    // two settings controlling that thread's cadence.
    // ---------------------------------------------------------------

    // What used to be TWO separate recursive_directory_iterator passes
    // (worktree_disk_usage_bytes + newest_file_mtime) over the exact same
    // tree, merged into ONE: one walk per build dir yielding size AND
    // newest mtime together. Same skip-list (node_modules/.git), same permission/
    // error tolerance as both functions above: an unstat-able entry is
    // skipped, a missing/unreadable `dir` returns the zero value
    // ({0, file_time_type::min()}), never a thrown exception.
    struct DirUsageAndMtime
    {
        std::uint64_t bytes = 0;
        // file_time_type::min(), NOT `{}` --
        // default construction of a time_point is its CLOCK'S EPOCH (a
        // real, comparably-"small-but-not-minimal" value), not the
        // minimum representable value newest_file_mtime's own "oldest
        // possible value" sentinel actually needs. A missing/empty
        // directory must compare equal to this exact sentinel (write_
        // build_census_json's own "0 means no real mtime" check, and LRU
        // eviction's own "sorts first" ordering both depend on it).
        std::filesystem::file_time_type newest_mtime = std::filesystem::file_time_type::min();
    };
    [[nodiscard]] DirUsageAndMtime walk_build_dir_usage_and_mtime(const std::filesystem::path& dir);

    // probe_build_budget_candidate above now calls walk_build_dir_usage_
    // and_mtime internally too (one walk, not two) — these two functions
    // are a test-only seam onto its own internal counter, incremented once
    // per successful recursive_directory_iterator CONSTRUCTION (i.e. once
    // per real walk, never once per file visited). A test resets the
    // counter, walks a temp tree of known shape, and asserts exactly one
    // increment per build dir — proving the combined walk actually ran
    // instead of the old two-walks-per-dir shape. Never read by production
    // code.
    void reset_build_dir_walk_count_for_test();
    [[nodiscard]] std::uint64_t build_dir_walk_count_for_test();

    // A second test-only seam,
    // this one for the SHUTDOWN race itself rather than the "one walk not
    // two" property above: set_slow_build_dir_walk_for_test(true) makes
    // every subsequent walk_build_dir_usage_and_mtime call sleep ~300ms
    // after its walk-count increment (still before any real traversal), so
    // a test can reliably destroy a Server mid-tick
    // (KAARNE_CENSUS_INTERVAL_SECONDS=1) and exercise the exact window
    // run_periodic_build_census_refresh's own stop-token check leaves
    // open: past that check, before the tick finishes, whatever
    // BuildCensusState it was handed must still be alive (see
    // Server.hpp's own build_census_state_ comment for the shutdown-time
    // use-after-free this closes). Off by default; a test that turns it on
    // must turn it back off before any later case runs -- doctest shares
    // this process's globals across cases in one binary.
    void set_slow_build_dir_walk_for_test(bool slow);

    // One row of the persisted census — build_root()/census.json's own
    // `{path, bytes, newestMtime, guard}` shape (`kind` is
    // NOT persisted on disk — it's inferred back from `path` on read, via
    // the exact same "starts with cargo-target-" rule enumerate_build_
    // dirs/census_build_budget already use, so the on-disk schema stays
    // exactly the four fields). `guard` is `""` when
    // this entry was walked fresh on the most recent refresher tick, or
    // `"locked"` when that tick found the dir's own builder lock
    // (`.ninja_lock`/`.cargo-lock`, reusing cmake_build_lock_held/
    // cargo_target_lock_held) held and skipped walking it entirely —
    // `bytes`/`newest_mtime` are then carried forward from the PREVIOUS
    // tick's own value for this same path (an honest "don't know if this
    // changed," never a fabricated 0), the per-entry half of the
    // "slightly stale numbers, disclosed" policy — the whole-census half
    // is `PersistedBuildCensus::at` below.
    struct BuildCensusEntry
    {
        std::filesystem::path path;
        BuildDirKind kind = BuildDirKind::Cmake;
        std::uint64_t bytes = 0;
        // Same file_time_type::min()-not-`{}` fix as DirUsageAndMtime
        // above -- a locked entry with no previous tick to carry forward
        // from must report the honest "no real mtime" sentinel, not the
        // clock epoch a bare `{}` would silently produce instead.
        std::filesystem::file_time_type newest_mtime = std::filesystem::file_time_type::min();
        std::string guard; // "" | "locked"
    };

    // The refresher's own persisted/in-memory shape. `at` is nullopt
    // before the very first successful tick — Server::BuildCensusState's
    // own initial value — so the worktrees-board route can tell "never
    // refreshed yet" apart from "refreshed a while ago" ("first request before any refresh -> empty entries with censusAt
    // null, no synchronous walk"). `interval` is the interval THIS census
    // was produced under (Server re-resolves RootsConfig::resolve_census_
    // interval_seconds() fresh every tick, so a live Settings change is
    // reflected here without a daemon restart).
    struct FolderCensus;   // FolderCensus.hpp
    struct ReclaimListing; // ReclaimTick.hpp

    struct PersistedBuildCensus
    {
        std::optional<std::chrono::system_clock::time_point> at;
        std::chrono::seconds interval{};
        std::vector<BuildCensusEntry> entries;
        // The folder census of every
        // root (FolderCensus.hpp), persisted as census.json's additive
        // `folders` key. Computed by the refresher at most every
        // kFolderCensusMinInterval and carried forward in between (its own
        // `at` says when); null until the first one. Shared and immutable so
        // a copy of this struct (current_build_census) stays cheap. NOT read
        // by the budget: `entries` above stay its only input.
        std::shared_ptr<const FolderCensus> folders;
        // The reclaim pass's last listing (every census
        // entry with its keep/reclaim decision and reason), persisted as census.json's additive `reclaim`
        // key. Set by the reap thread's tick, carried forward by the refresher; null until the first one.
        std::shared_ptr<const ReclaimListing> reclaim;
    };

    // true iff `build_root()/.gate-lock` exists — the SAME path the GATE
    // protocol's own `mkdir .../.gate-lock` / `rm -rf .../.gate-lock`
    // mutex uses (a directory, but this just checks existence, not type,
    // same as every other exists() probe in this file). The refresher's
    // own tick loop (Server.cpp) checks this — gated behind RootsConfig's
    // own `census_pause_during_gate` setting (default true) — before
    // calling refresh_build_census below at all; when paused, NEITHER the
    // in-memory copy nor census.json changes this tick, so `at` simply
    // gets staler until the gate lifts (exposed to a caller via
    // `censusStale`, never silently hidden).
    [[nodiscard]] bool census_gate_lock_present();

    // One refresher tick's own pure logic (no gate/
    // pause decision in here — the caller, Server::run_periodic_build_
    // census_refresh, decides whether to call this at all this tick, via
    // census_gate_lock_present()/RootsConfig::resolve_census_pause_
    // during_gate() above): walks build_root() via enumerate_build_dirs'
    // own layout (same one-level-deep cargo-target-*/repo-slug/branch-slug
    // shape census_build_budget uses), skipping (carrying `previous`'s own
    // value forward instead) any dir whose builder lock is currently held.
    // `previous` is std::nullopt on this daemon's very first tick — every
    // dir found already locked on that first tick alone reports the
    // honest zero value, having nothing to carry forward from. Exposed
    // directly (rather than only reachable through the daemon thread) so
    // a test can drive it against a temp build_root() of known shape
    // without spinning up a real Server.
    [[nodiscard]] PersistedBuildCensus refresh_build_census(
        const std::optional<PersistedBuildCensus>& previous, std::chrono::seconds interval);

    // `build_root() / "census.json"` — the persisted
    // census's path.
    [[nodiscard]] std::filesystem::path build_census_path();

    // Writes `census` to build_census_path() atomically (temp file next to
    // it, then std::filesystem::rename — never a caller, or a concurrent
    // reader outside this process, observing a half-written file). `at`
    // serializes as an ISO-8601 UTC string (format_system_time_utc below)
    // or JSON null before the first tick; each entry's `newestMtime`
    // serializes as Unix seconds (0 for file_time_type::min(), the "empty
    // directory" sentinel) — same convention the worktrees-board route's
    // own `lastWriteUnixSeconds` field already uses, so a consumer never
    // needs two different epoch conventions. This is a durability/audit
    // artifact for a restarted daemon or a human inspecting it by hand —
    // the daemon's OWN cross-thread read path is the in-memory copy
    // (Server::BuildCensusState), never a re-parse of this file.
    [[nodiscard]] std::expected<void, Error> write_build_census_json(const PersistedBuildCensus& census);

    // "%Y-%m-%dT%H:%M:%SZ", UTC — same shape as this file's own (internal)
    // format_file_time_utc, for a std::chrono::system_clock::time_point
    // instead of a std::filesystem::file_time_type. Exposed here (public,
    // unlike format_file_time_utc) because both write_build_census_json
    // above and the worktrees-board route's own `censusAt` field
    // (ApiRoutes.cpp) need to render the exact same `PersistedBuildCensus::
    // at` value the same way.
    [[nodiscard]] std::string format_system_time_utc(std::chrono::system_clock::time_point time);

    // Builds ONE BuildBudgetCandidate from an ALREADY-KNOWN size/mtime
    // (a persisted census entry, or probe_build_budget_candidate's own
    // fresh walk) plus an already-known lock state — recomputes ONLY the
    // cheap, non-walking guards (exempt's path-pattern check,
    // running_session against `session_records`) fresh every time, since
    // running_session in particular can change between two calls a few
    // minutes apart even when the underlying disk hasn't. This is the ONE
    // place `reason`/exempt/running_session composition happens now —
    // probe_build_budget_candidate above and build_budget_census_from_
    // persisted below both call this rather than duplicating it, so the
    // live-walk path and the persisted-census path can never drift on
    // what counts as "eligible."
    [[nodiscard]] BuildBudgetCandidate build_budget_candidate_from_cached(
        const std::filesystem::path& path, BuildDirKind kind, std::uint64_t size_bytes,
        std::filesystem::file_time_type last_write, bool lock_held, const std::vector<ReapSessionRecord>& session_records);

    // The reap tick's own "consume the persisted
    // census" entry point: converts a PersistedBuildCensus
    // (Server's in-memory copy, handed down through run_build_budget_tick
    // below) into the SAME BuildBudgetCensus shape census_build_budget
    // produces, via build_budget_candidate_from_cached per entry — no
    // filesystem walk happens in this function. `kind` for each entry is
    // inferred from its own path (the "cargo-target-" prefix rule), never
    // persisted on disk (see BuildCensusEntry's own comment).
    [[nodiscard]] BuildBudgetCensus build_budget_census_from_persisted(
        const PersistedBuildCensus& persisted, const std::vector<ReapSessionRecord>& session_records);

    // Pure arithmetic over an already-computed census, no
    // disk access: if `census.total_bytes <= budget_bytes`, `to_evict` is
    // empty and `over_budget_bytes` is 0 (nothing to do). Otherwise,
    // ELIGIBLE candidates only (BuildBudgetCandidate::eligible()) are
    // sorted oldest-`last_write`-first (true LRU order) and accumulated
    // into `to_evict` until the running total freed would bring usage to
    // AT OR BELOW `budget_bytes` -- never further (no over-eviction: the
    // moment the running sum reaches `over_budget_bytes`, this stops,
    // even if the next candidate in line is only a few bytes and evicting
    // it too would "round nicely"). If every eligible candidate combined
    // still isn't enough (every remaining candidate is guarded/exempt),
    // `to_evict` simply contains everything eligible -- this never
    // fabricates evicting a guarded one to close the gap.
    struct BuildBudgetEvictionPlan
    {
        std::vector<BuildBudgetCandidate> to_evict; // oldest-last_write-first
        std::uint64_t used_bytes = 0;
        std::uint64_t budget_bytes = 0;
        std::uint64_t over_budget_bytes = 0; // 0 when already at or under budget
    };
    [[nodiscard]] BuildBudgetEvictionPlan plan_build_budget_eviction(const BuildBudgetCensus& census, std::uint64_t budget_bytes);

    // The ONE place a build-budget candidate is actually
    // deleted, auto tick or manual per-row "Reap" button alike (same
    // division reap_one_worktree already draws for reap_worktrees).
    // Re-probes `path`/`kind` fresh via probe_build_budget_candidate
    // (NEVER trusts a caller's own possibly-stale BuildBudgetCandidate --
    // the API route's own "never trust the client" rule) and refuses
    // (deleted=false, `reason` says why) unless eligible() right now.
    // When eligible, deletes the whole directory via remove_directory_
    // with_retry (5x backoff, the same mechanism reap_one_
    // worktree uses for build/) -- the JUNCTION at `<worktree_path>/build`
    // pointing at a deleted Cmake candidate is deliberately NOT unlinked
    // here (unlike reap_one_worktree's own build/ deletion): a worktree
    // whose owning session already exited leaves that junction dangling
    // exactly the way an already-removed worktree does, harmless until
    // the NEXT build recreates the target directory fresh.
    struct BuildBudgetDeleteOutcome
    {
        bool deleted = false;
        std::uint64_t bytes_freed = 0;
        std::string reason;
    };
    [[nodiscard]] BuildBudgetDeleteOutcome reap_one_build_candidate(
        const std::filesystem::path& path, BuildDirKind kind, const std::vector<ReapSessionRecord>& session_records);

    // The ONE mode-dispatch step Server::run_periodic_
    // worktree_reap's own daily tick calls: "manual" (any `reap_mode`
    // other than exactly "auto" — resolve_build_reap_mode already
    // normalizes/validates to lowercase "auto"|"manual" before a caller
    // ever sees it, so this is never handed anything else in practice)
    // computes NOTHING and deletes NOTHING (`ran=false`, `plan`/
    // `outcomes` stay default-constructed) — the board/CLI compute their
    // own census on demand instead, this tick has no work to do at all.
    // "auto" runs census_build_budget + plan_build_budget_eviction, then
    // reap_one_build_candidate for every planned candidate in LRU order —
    // the SAME guards re-checked immediately before each delete
    // (reap_one_build_candidate's own "never trust a stale probe" rule).
    // Extracted as its own function (rather than left inline in
    // Server.cpp) purely so "manual mode never deletes" and "auto mode
    // deletes only guard-passing candidates" are both directly unit-
    // testable without spinning up a whole daemon tick.
    struct BuildBudgetTickResult
    {
        bool ran = false; // false in manual mode -- nothing computed, nothing deleted
        BuildBudgetEvictionPlan plan;
        std::vector<BuildBudgetDeleteOutcome> outcomes; // one per plan.to_evict entry, same order
    };
    // `persisted_census` is a new,
    // OPTIONAL parameter (default std::nullopt, so every pre-existing
    // caller/test keeps its exact old behavior unchanged): when provided
    // (Server::run_periodic_worktree_reap now passes its own build-census
    // refresher's in-memory copy), auto mode builds its census via
    // build_budget_census_from_persisted (below) instead of walking
    // build_root() itself via census_build_budget -- the reap
    // READS the persisted census, never walks. Falls back to
    // the old live census_build_budget(session_records) walk when
    // `persisted_census` is nullopt (no refresher tick has completed yet,
    // or a caller/test that doesn't pass one) -- eviction must never
    // silently do nothing just because the refresher hasn't caught up.
    [[nodiscard]] BuildBudgetTickResult run_build_budget_tick(
        const std::string& reap_mode, std::uint64_t budget_bytes, const std::vector<ReapSessionRecord>& session_records,
        const std::optional<PersistedBuildCensus>& persisted_census = std::nullopt, double min_idle_hours = 0.0);
    // `min_idle_hours` > 0: in auto mode a
    // candidate younger than that (build_dir_idle_below, above) is made
    // ineligible before planning (exempt, reason "idle Xh < Nh
    // (build_reap_after_hours)") and re-checked fresh immediately before
    // each delete (deleted=false when it got younger since the census).
    // 0 = unchanged behaviour.

    // Renders a BuildBudgetCensus as a human-readable table -- one line
    // per candidate (path, kind, size in MB, last-write UTC, lockHeld,
    // runningSession, exempt, eligible, reason), plus a summary line
    // (used/budget/over-budget bytes, reap mode). Shared by `kaarne
    // --list-build-candidates` (prints it to stdout, the DRY RUN)
    // and its own test.
    [[nodiscard]] std::string format_build_budget_candidates_table(
        const BuildBudgetCensus& census, std::uint64_t budget_bytes, const std::string& reap_mode);
} // namespace kaarne::Orchestrator
