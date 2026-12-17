// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// A CLion run against
// the generated preset used to come out pointed at the old home's build and cache folders:
// the process that WROTE CMakeUserPresets.json (a terminal
// session with KAARNE_BUILD_ROOT/KAARNE_CACHE_ROOT exported by hand) is not
// the same process that reads it back (CLion, launched from Explorer/a
// service, never inherits a shell-only env var) -- so a root that only
// ever lived in one shell's environment was invisible everywhere else.
//
// FIX: build_root()/cache_root()/central_worktrees_root() (Worktree.hpp)
// now resolve through resolve_root_with_source() below instead of a bare
// getenv() -- a value written once via `kaarne --set-root <kind> <path>`
// (persisted here, in config.json) is visible to EVERY process on the
// machine, env var or not. Resolution order, every root, always:
//     explicit env var (KAARNE_BUILD_ROOT/KAARNE_CACHE_ROOT/
//     KAARNE_WORKTREES_ROOT)  >  config.json  >  hardcoded default
// -- an env var still wins when set, so nothing already relying on it
// (every existing test in worktree_test.cpp, the worktree
// launcher machinery) changes behavior.
//
// Config location: kaarne_home_dir()/config.json. Deliberately resolved
// via KAARNE_HOME (or USERPROFILE/HOME directly) -- NEVER through
// build_root()/cache_root()/central_worktrees_root() or their own env
// vars -- so the config file's own location can never depend on the
// values it stores (no circularity: you'd need to already know where
// config.json is to compute a root, and you'd need a root to find
// config.json).

#include "kaarne/Error.hpp"

#include <chrono>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace kaarne::Storage
{
    class Database;
}

namespace kaarne::Orchestrator
{
    // The three roots FIX A persists. Deliberately just these three --
    // central_quick_chat_root() (KAARNE_QUICK_CHAT_ROOT) is a separate,
    // pre-existing seam this task's own scope fence leaves alone.
    enum class RootKind
    {
        Build,
        Cache,
        Worktrees,
    };

    // What `kaarne --show-roots` prints per root, and what a resolved
    // value's own provenance is for any other caller that cares.
    enum class RootSource
    {
        Env,
        Config,
        Default,
    };

    // "env" | "config" | "default" -- the exact token --show-roots prints.
    [[nodiscard]] std::string root_source_label(RootSource source);

    struct RootResolution
    {
        std::filesystem::path value;
        RootSource source{RootSource::Default};
    };

    // `~/.kaarne` by default (USERPROFILE on Windows, HOME elsewhere), or
    // KAARNE_HOME verbatim when set -- the ENV RULE seam a test (or an
    // operator who wants config.json somewhere other than the real home
    // directory) points at instead. See this file's own top comment for
    // why this is intentionally independent of build_root()/cache_root()/
    // central_worktrees_root() and their env vars.
    [[nodiscard]] std::filesystem::path kaarne_home_dir();

    // kaarne_home_dir() / "config.json" -- the one file this whole module
    // reads and writes.
    [[nodiscard]] std::filesystem::path roots_config_path();

    // The three persisted roots, each optional: unset means "nothing
    // written for this root yet, fall through to the hardcoded default".
    // Deliberately just these three fields -- a config.json this module
    // reads that ALSO carries an unrelated key (a future feature's own
    // settings) round-trips that key untouched through the raw-JSON path
    // save_roots_config uses internally, never truncating the file to
    // just these three.
    struct RootsConfig
    {
        std::optional<std::string> build_root;
        std::optional<std::string> cache_root;
        std::optional<std::string> worktrees_root;
    };

    // Tolerant of a missing OR corrupt config.json -- returns an
    // all-nullopt RootsConfig rather than throwing either way. A first
    // run (no file yet) and a hand-edited-badly file are both routine,
    // not exceptional: neither should ever crash the daemon or a CLI
    // subcommand that just wants to resolve a root.
    [[nodiscard]] RootsConfig load_roots_config();

    // Merges `config`'s three known fields into whatever JSON object
    // already sits at roots_config_path() (an unrelated key survives),
    // creating the parent directory and the file if neither exists yet.
    [[nodiscard]] std::expected<void, Error> save_roots_config(const RootsConfig& config);

    // The env var name / config.json key for one root kind -- the ONE
    // place both are spelled out, so resolve_root_with_source/set_root/
    // --show-roots/the migration below can never drift against each
    // other or against a second, hand-copied literal.
    [[nodiscard]] std::string root_env_var_name(RootKind kind);
    [[nodiscard]] std::string root_config_key(RootKind kind);

    // The default tier for this root (USERPROFILE/HOME, falling back to
    // cwd if neither is set, same as every other root in this codebase).
    // Always <home>/.kaarne/<leaf> (root_new_default_value). A
    // folder under an earlier home name is never looked at: such a root is
    // used only when it is set explicitly (env or --set-root), in place.
    [[nodiscard]] std::filesystem::path root_default_value(RootKind kind);

    // <home>/.kaarne/<leaf>.
    [[nodiscard]] std::filesystem::path root_new_default_value(RootKind kind);

    // The one function build_root()/cache_root()/central_worktrees_root()
    // (Worktree.cpp) now delegate to -- env, then config.json, then the
    // hardcoded default, per this file's own top-of-file comment.
    [[nodiscard]] RootResolution resolve_root_with_source(RootKind kind);

    // `kaarne --set-root <build|cache|worktrees> <path>` -- validates
    // `new_path` (must be non-empty; resolved to an absolute path against
    // the current working directory if given relative), creates the
    // directory if it doesn't exist yet, writes it into config.json
    // (leaving the other two roots untouched), and returns the resolved
    // absolute path the CLI echoes back. Note: an env var for this SAME
    // root still wins at READ time per the resolution order above --
    // --set-root always writes config.json, but a shell with
    // KAARNE_BUILD_ROOT still exported keeps resolving to the env value
    // until that shell's own env var is cleared. That's the exact
    // asymmetry FIX A exists to close for every OTHER process on the
    // machine (CLion, a freshly spawned daemon, a service) -- they never
    // had that shell's env var in the first place.
    [[nodiscard]] std::expected<std::filesystem::path, Error> set_root(RootKind kind, const std::filesystem::path& new_path);

    // Daemon-startup migration: for EACH root independently, if config.json has no value
    // for it yet AND the matching env var is currently set, copy the env
    // value into config.json. Naturally idempotent -- once a key exists
    // in config.json (written by this or by set_root) it is never
    // overwritten again, so this is safe to call unconditionally on
    // every startup, not gated behind a separate "have I migrated
    // already" flag. Returns the count of roots actually copied, so the
    // one call site (Server.cpp startup) can log the one line
    // only when something actually happened.
    int migrate_env_roots_to_config_once();

    // The build-root disk BUDGET's own two settings, persisted alongside
    // the three roots above but resolved through their own helpers since
    // their value types differ from a bare path (a byte count, and an
    // "auto"|"manual" mode string). Same env > config.json > default
    // precedence as resolve_root_with_source, and the same config.json
    // file (roots_config_path()) -- a config.json with only roots, only
    // budget/reap, or a mix of both round-trips every key untouched,
    // exactly like save_roots_config's own merge guarantee.
    inline constexpr std::uint64_t kDefaultBuildBudgetBytes = 40ULL * 1024 * 1024 * 1024; // 40 GiB
    // "manual" until the user flips it -- automatic deletion is opt-in.
    [[nodiscard]] std::string default_build_reap_mode();

    [[nodiscard]] std::string build_budget_env_var_name(); // KAARNE_BUILD_BUDGET_BYTES
    [[nodiscard]] std::string build_reap_env_var_name();   // KAARNE_BUILD_REAP
    [[nodiscard]] std::string build_budget_config_key();   // "build_budget_bytes" (a JSON number, bytes)
    [[nodiscard]] std::string build_reap_config_key();     // "build_reap" (a JSON string, "auto"|"manual")

    struct BuildBudgetResolution
    {
        std::uint64_t bytes = kDefaultBuildBudgetBytes;
        RootSource source = RootSource::Default;
    };
    struct BuildReapResolution
    {
        std::string mode; // "auto" | "manual" -- never anything else once resolved
        RootSource source = RootSource::Default;
    };

    // Accepts a plain non-negative integer byte count, or one with a
    // trailing K/M/G/T size suffix (case-insensitive, an optional
    // trailing 'B' tolerated -- "40G", "40GB", "500M", "1024" all parse),
    // interpreted as binary multiples (1024-based) per this task's own
    // "40G = 40 GiB" wording. Leading/trailing whitespace is trimmed.
    // std::nullopt for anything else: empty, negative, a bare suffix with
    // no digits, trailing garbage after the (optional) 'B', or an
    // overflowing value -- this is a CLI/env-var parser that must fail
    // closed, never silently clamp a typo into some other number.
    [[nodiscard]] std::optional<std::uint64_t> parse_byte_size(const std::string& text);

    // env (KAARNE_BUILD_BUDGET_BYTES, parsed via parse_byte_size -- a
    // present-but-unparseable env value is treated as unset, falling
    // through to config.json/default rather than silently resolving to
    // 0) > config.json's own build_budget_bytes (a JSON number; a
    // present-but-non-numeric field is likewise treated as unset) >
    // kDefaultBuildBudgetBytes.
    [[nodiscard]] BuildBudgetResolution resolve_build_budget_bytes();

    // env (KAARNE_BUILD_REAP) > config.json's own build_reap > "manual" --
    // a present-but-invalid value (anything other than "auto"/"manual",
    // case-insensitive) at either the env or config tier is treated as
    // unset for THAT tier, falling through the same way an unparseable
    // budget value does above, never crashing or defaulting to "auto"
    // ("automatic deletion must be opt-in").
    [[nodiscard]] BuildReapResolution resolve_build_reap_mode();

    // `kaarne --set-build-budget <bytes|NG>` -- parses `raw_value` via
    // parse_byte_size, persists the resulting byte count (a JSON number,
    // never the original suffixed string) into config.json, and returns
    // it for the CLI to echo back. Rejects (Error) an unparseable
    // `raw_value` without writing anything.
    [[nodiscard]] std::expected<std::uint64_t, Error> set_build_budget_bytes(const std::string& raw_value);

    // `kaarne --set-build-reap auto|manual` -- validates `raw_mode`
    // against the two-word vocabulary (case-insensitive, normalized to
    // lowercase before persisting), persists it into config.json, and
    // returns the normalized mode for the CLI to echo back. Rejects
    // (Error) anything else without writing anything.
    [[nodiscard]] std::expected<std::string, Error> set_build_reap_mode(const std::string& raw_mode);

    // The per-repo
    // concurrent-worktree cap. A pool-tag measurement found the only tags that actually correlate with
    // worktree count (fltmgr.sys FMfn, ntfs.sys FCB_DATA) grow a modest,
    // fully-reversible ~1.3 MB/worktree and return to baseline on
    // removal -- no leak from worktree churn itself, so this cap exists
    // for disk/CPU/process-count headroom, not to chase the separate,
    // a third-party real-time filter driver's own, unrelated pool growth
    // that measurement also found (that one is reclaimed by a service restart, never by
    // a worktree cap).
    // Same env > config.json > default precedence as every other
    // root/setting in this file, persisted in the SAME config.json
    // (roots_config_path()) next to the other keys. 8 by default --
    // the platform's own child-process cap, per the task body -- 0 means
    // unlimited (an explicit opt-out, never "unset, so fall through").
    inline constexpr int kDefaultMaxWorktreesPerRepo = 8;

    [[nodiscard]] std::string max_worktrees_env_var_name(); // KAARNE_MAX_WORKTREES_PER_REPO
    [[nodiscard]] std::string max_worktrees_config_key();   // "max_worktrees_per_repo"

    struct MaxWorktreesResolution
    {
        int value = kDefaultMaxWorktreesPerRepo;
        RootSource source = RootSource::Default;
    };

    // Accepts a plain non-negative base-10 integer only -- no K/M/G/T
    // suffix: this is a worktree COUNT, not a byte size, so parse_byte_
    // size's own suffix vocabulary would be a confusing false affordance
    // here. std::nullopt for anything else (empty, negative, a leading
    // '+', any non-digit character, or a value that overflows int) --
    // fails closed, same "never silently clamp a typo into some other
    // number" stance as parse_byte_size.
    [[nodiscard]] std::optional<int> parse_worktree_cap(const std::string& text);

    // env (KAARNE_MAX_WORKTREES_PER_REPO, parsed via parse_worktree_cap --
    // present-but-unparseable is treated as unset, falling through to
    // config.json/default rather than silently resolving to 0) >
    // config.json's own max_worktrees_per_repo (a JSON number; a
    // present-but-non-numeric or negative field is likewise treated as
    // unset) > kDefaultMaxWorktreesPerRepo.
    [[nodiscard]] MaxWorktreesResolution resolve_max_worktrees_per_repo();

    // `kaarne --set-max-worktrees <n>` -- parses `raw_value` via parse_
    // worktree_cap, persists the resulting count into config.json, and
    // returns it for the CLI to echo back. Rejects (Error) an
    // unparseable `raw_value` without writing anything.
    [[nodiscard]] std::expected<int, Error> set_max_worktrees_per_repo(const std::string& raw_value);

    // A local
    // per-machine sccache disk cache remains the DEFAULT, and a shared
    // S3-compatible backend (e.g. MinIO beside kaarned) is opt-in,
    // configured ONCE in instance settings here and delivered to every
    // worktree/runner through the generated preset/launcher env
    // (Worktree.cpp's sccache_environment()) -- never by editing a repo.
    // Same env > config.json > default precedence, same config.json file,
    // as every other setting in this header. Credentials are NEVER part
    // of this struct or config.json -- sccache reads AWS_ACCESS_KEY_ID/
    // AWS_SECRET_ACCESS_KEY (or the standard AWS credential chain) from
    // its OWN process environment at spawn time; the operator sets those
    // in the daemon's environment (scripts/dev/run-live-server.bat) or the runner's,
    // never through Kaarne. See worktree_test.cpp's leak-test extension
    // for the assertion this is never violated.
    enum class CacheBackend
    {
        Local,
        S3,
    };

    // "local" | "s3" -- the exact token config.json/env/--show-roots use.
    [[nodiscard]] std::string cache_backend_label(CacheBackend backend);

    // Case-insensitive "local"/"s3" -> CacheBackend; std::nullopt for
    // anything else (fails closed, same stance as every other parser in
    // this file -- never silently defaults an unrecognized value to
    // Local).
    [[nodiscard]] std::optional<CacheBackend> parse_cache_backend(const std::string& text);

    [[nodiscard]] std::string cache_backend_env_var_name();    // KAARNE_CACHE_BACKEND
    [[nodiscard]] std::string cache_backend_config_key();      // "cache_backend"
    [[nodiscard]] std::string cache_s3_endpoint_env_var_name();  // KAARNE_CACHE_S3_ENDPOINT
    [[nodiscard]] std::string cache_s3_endpoint_config_key();    // "cache_s3_endpoint"
    [[nodiscard]] std::string cache_s3_bucket_env_var_name();    // KAARNE_CACHE_S3_BUCKET
    [[nodiscard]] std::string cache_s3_bucket_config_key();      // "cache_s3_bucket"
    [[nodiscard]] std::string cache_s3_region_env_var_name();    // KAARNE_CACHE_S3_REGION
    [[nodiscard]] std::string cache_s3_region_config_key();      // "cache_s3_region"
    [[nodiscard]] std::string cache_s3_prefix_env_var_name();    // KAARNE_CACHE_S3_PREFIX
    [[nodiscard]] std::string cache_s3_prefix_config_key();      // "cache_s3_key_prefix"
    [[nodiscard]] std::string cache_s3_use_ssl_env_var_name();   // KAARNE_CACHE_S3_USE_SSL
    [[nodiscard]] std::string cache_s3_use_ssl_config_key();     // "cache_s3_use_ssl"

    // "kaarne/" -- applied whenever neither env nor config.json
    // set a prefix, so every object this instance ever writes into a shared
    // bucket is namespaced by default (a bucket shared with other
    // tenants/projects never collides on bare object keys). A configured S3
    // backend persisted its own prefix (set_cache_backend) and keeps it. An
    // env-only setup that named no prefix starts a cold cache under the new
    // namespace: objects under the old prefix are neither read nor deleted.
    [[nodiscard]] std::string default_cache_s3_key_prefix();

    // The fully-resolved backend configuration a caller (sccache_
    // environment(), --show-roots, --show-roots-style CLIs) can
    // act on directly -- s3_key_prefix/s3_use_ssl always carry a real
    // value (defaulted), the others are std::nullopt when never
    // configured (meaningful only when backend == S3; harmless leftovers
    // in config.json from a prior "s3" setup are still resolved and
    // returned even while backend == Local, so switching back to "s3"
    // later doesn't require re-entering them).
    struct CacheBackendConfig
    {
        CacheBackend backend = CacheBackend::Local;
        std::optional<std::string> s3_endpoint;
        std::optional<std::string> s3_bucket;
        std::optional<std::string> s3_region;
        std::string s3_key_prefix;
        bool s3_use_ssl = true;
    };

    struct CacheBackendResolution
    {
        CacheBackendConfig config;
        RootSource backend_source = RootSource::Default; // where `backend` itself came from
    };

    // env (KAARNE_CACHE_BACKEND, parsed via parse_cache_backend -- present
    // but unparseable is treated as unset, falling through) >
    // config.json's own cache_backend > CacheBackend::Local. Each s3_*
    // field independently resolves env > config.json > (nullopt or the
    // documented default), regardless of which tier `backend` itself
    // resolved from.
    [[nodiscard]] CacheBackendResolution resolve_cache_backend();

    // `kaarne --set-cache-backend local|s3 [--endpoint <url>] [--bucket
    // <name>] [--region <region>] [--prefix <key-prefix>] [--use-ssl
    // true|false]` -- validates `raw_backend`, persists it and any of the
    // optional s3_* fields actually passed (omitted fields are left
    // untouched in config.json, same merge discipline as save_roots_
    // config). Setting backend to "s3" requires an endpoint AND a bucket
    // to be resolvable afterward -- either passed in this call or already
    // present in config.json from a prior call -- and rejects (Error,
    // nothing written) otherwise; "local" never requires them. Never
    // accepts or persists AWS_* credentials -- there is no field for
    // them.
    [[nodiscard]] std::expected<CacheBackendConfig, Error> set_cache_backend(
        const std::string& raw_backend, std::optional<std::string> endpoint, std::optional<std::string> bucket,
        std::optional<std::string> region, std::optional<std::string> prefix, std::optional<bool> use_ssl);

    // A background refresher
    // thread persists {size, newest mtime, at} per build dir instead of
    // the worktrees-board route and the reap each walking build_root() on
    // their own schedule — the refresher's own two knobs, same env > config.json >
    // default precedence and the SAME config.json file (roots_config_
    // path()) as every other setting in this header.
    inline constexpr int kDefaultCensusIntervalSeconds = 300; // 5 minutes
    inline constexpr bool kDefaultCensusPauseDuringGate = true; // opt-OUT, not opt-in

    [[nodiscard]] std::string census_interval_env_var_name();         // KAARNE_CENSUS_INTERVAL_SECONDS
    [[nodiscard]] std::string census_interval_config_key();           // "census_interval_seconds"
    [[nodiscard]] std::string census_pause_during_gate_env_var_name(); // KAARNE_CENSUS_PAUSE_DURING_GATE
    [[nodiscard]] std::string census_pause_during_gate_config_key();   // "census_pause_during_gate"

    struct CensusIntervalResolution
    {
        int seconds = kDefaultCensusIntervalSeconds;
        RootSource source = RootSource::Default;
    };
    struct CensusPauseDuringGateResolution
    {
        bool value = kDefaultCensusPauseDuringGate;
        RootSource source = RootSource::Default;
    };

    // env (KAARNE_CENSUS_INTERVAL_SECONDS, parsed via parse_worktree_cap --
    // this is a second plain-non-negative-integer COUNT-shaped setting, no
    // K/M/G/T byte-size vocabulary here either) > config.json's own
    // census_interval_seconds > kDefaultCensusIntervalSeconds. A present-
    // but-unparseable value at either tier is treated as unset, same fail-
    // closed stance as every other resolve_* function in this file. "0" is
    // accepted at face value (an operator's own choice to refresh every
    // tick) -- unlike max_worktrees_per_repo, 0 has no "unlimited" special
    // meaning here.
    [[nodiscard]] CensusIntervalResolution resolve_census_interval_seconds();

    // `kaarne --set-census-interval <seconds>` -- validates `raw_value` via
    // parse_worktree_cap, persists the resulting second count into
    // config.json, and returns it for the CLI to echo back. Rejects
    // (Error) an unparseable/negative `raw_value` without writing
    // anything.
    [[nodiscard]] std::expected<int, Error> set_census_interval_seconds(const std::string& raw_value);

    // env (KAARNE_CENSUS_PAUSE_DURING_GATE, "true"/"false"/"1"/"0" -- same
    // vocabulary as cache_s3_use_ssl's own parser) > config.json's own
    // census_pause_during_gate > true. A present-but-unparseable value at
    // either tier is treated as unset, never a silent guess.
    [[nodiscard]] CensusPauseDuringGateResolution resolve_census_pause_during_gate();

    // Persists census_pause_during_gate (a JSON
    // boolean) into config.json for PUT /api/instance/build-settings; returns the value written.
    [[nodiscard]] std::expected<bool, Error> set_census_pause_during_gate(bool value);

    // The daemon's
    // session-AGE worktree reaper (Orchestrator::reap_terminal_session_
    // worktrees, run from Server's periodic reap thread). Two settings,
    // same env > config.json > default precedence and the same
    // config.json as everything else here:
    //   session_reap_enabled     -- default FALSE: the automatic reaper
    //                               never deletes anything until the
    //                               user turns it on (`kaarne
    //                               --set-session-reap on`).
    //   session_reap_after_hours -- default 24; a worktree is reapable
    //                               once every owning session has been
    //                               terminal this long. 0 = off (the
    //                               daemon tick does nothing even when
    //                               enabled).
    // The user-run CLI (`kaarne --reap-worktrees`) ignores the enabled
    // flag (running it IS the user's decision) and defaults its
    // `--older-than` to session_reap_after_hours (24 when that is 0).
    inline constexpr bool kDefaultSessionReapEnabled = false;
    inline constexpr int kDefaultSessionReapAfterHours = 24;

    [[nodiscard]] std::string session_reap_enabled_env_var_name();     // KAARNE_SESSION_REAP_ENABLED
    [[nodiscard]] std::string session_reap_enabled_config_key();       // "session_reap_enabled"
    [[nodiscard]] std::string session_reap_after_hours_env_var_name(); // KAARNE_SESSION_REAP_AFTER_HOURS
    [[nodiscard]] std::string session_reap_after_hours_config_key();   // "session_reap_after_hours"

    struct SessionReapEnabledResolution
    {
        bool value = kDefaultSessionReapEnabled;
        RootSource source = RootSource::Default;
    };
    struct SessionReapAfterHoursResolution
    {
        int hours = kDefaultSessionReapAfterHours;
        RootSource source = RootSource::Default;
    };

    // "true"/"false"/"1"/"0" (plus "on"/"off" for the setter) -- a
    // present-but-unparseable value at either tier is treated as unset.
    [[nodiscard]] SessionReapEnabledResolution resolve_session_reap_enabled();
    // Plain non-negative integer hours (parse_worktree_cap's vocabulary).
    [[nodiscard]] SessionReapAfterHoursResolution resolve_session_reap_after_hours();

    // `kaarne --set-session-reap on|off|true|false|1|0` -- persists
    // session_reap_enabled; Error (nothing written) on anything else.
    [[nodiscard]] std::expected<bool, Error> set_session_reap_enabled(const std::string& raw_value);

    // The opt-in for reaping
    // worktrees (and orphan build dirs) NO agent_session row owns, see
    // SessionAgeReapOptions::include_unowned in Worktree.hpp. Two settings,
    // same env > config.json > default precedence, read by the daemon's
    // session-age tick (which must itself be enabled: session_reap_enabled)
    // and, for the threshold, by the user-run CLI:
    //   reap_unowned_enabled    -- default FALSE. KAARNE_REAP_UNOWNED_ENABLED.
    //   reap_unowned_after_days -- default 7, >= 1. KAARNE_REAP_UNOWNED_AFTER_DAYS.
    //                              A tree / build dir idle for less than this
    //                              is kept.
    // `kaarne --reap-worktrees --include-unowned` ignores the enabled flag
    // (running it IS the decision) and defaults its threshold to the days.
    inline constexpr bool kDefaultReapUnownedEnabled = false;
    inline constexpr int kDefaultReapUnownedAfterDays = 7;

    [[nodiscard]] std::string reap_unowned_enabled_env_var_name();    // KAARNE_REAP_UNOWNED_ENABLED
    [[nodiscard]] std::string reap_unowned_enabled_config_key();      // "reap_unowned_enabled"
    [[nodiscard]] std::string reap_unowned_after_days_env_var_name(); // KAARNE_REAP_UNOWNED_AFTER_DAYS
    [[nodiscard]] std::string reap_unowned_after_days_config_key();   // "reap_unowned_after_days"

    struct ReapUnownedEnabledResolution
    {
        bool value = kDefaultReapUnownedEnabled;
        RootSource source = RootSource::Default;
    };
    struct ReapUnownedAfterDaysResolution
    {
        int days = kDefaultReapUnownedAfterDays;
        RootSource source = RootSource::Default;
    };
    [[nodiscard]] ReapUnownedEnabledResolution resolve_reap_unowned_enabled();
    // A present value < 1 or unparseable at either tier is treated as unset.
    [[nodiscard]] ReapUnownedAfterDaysResolution resolve_reap_unowned_after_days();

    // One switch per reclaim
    // kind for the daemon's reclaim pass (Orchestrator/ReclaimTick.hpp). EVERY switch defaults to FALSE:
    // with a switch off the pass only LISTS what it would reclaim (log + census.json `reclaim`); turning
    // a kind on in config.json is the user's act. Same env > config.json > default precedence as the
    // settings above; a value that is not a boolean at a tier is treated as unset there.
    //   reclaim_job_temp_enabled      KAARNE_RECLAIM_JOB_TEMP_ENABLED      build_root()/tmp/bj_*
    //   reclaim_job_logs_enabled      KAARNE_RECLAIM_JOB_LOGS_ENABLED      build_root()/jobs/<repo>/<worktree>
    //   reclaim_test_scratch_enabled  KAARNE_RECLAIM_TEST_SCRATCH_ENABLED  test scratch (t/*, kind test-scratch)
    //   reclaim_scratch_enabled       KAARNE_RECLAIM_SCRATCH_ENABLED       scratch/* (reserve kind=scratch)
    //   reclaim_extra_build_enabled   KAARNE_RECLAIM_EXTRA_BUILD_ENABLED   extra-build/*, -release/-zi/... siblings
    //   reclaim_legacy_enabled        KAARNE_RECLAIM_LEGACY_ENABLED        adopted folders past keepUntil
    //   reclaim_unmanifested_enabled  KAARNE_RECLAIM_UNMANIFESTED_ENABLED  a second gate for folders without a manifest
    // `kind` is one of the seven names above without the prefix/suffix ("job_temp" ... "unmanifested").
    inline constexpr bool kDefaultReclaimSwitchEnabled = false;
    [[nodiscard]] std::vector<std::string> reclaim_switch_kinds();                     // the seven, in the order above
    [[nodiscard]] std::string reclaim_switch_config_key(std::string_view kind);       // "reclaim_<kind>_enabled"
    [[nodiscard]] std::string reclaim_switch_env_var_name(std::string_view kind);     // "KAARNE_RECLAIM_<KIND>_ENABLED"
    struct ReclaimSwitchResolution
    {
        bool value = kDefaultReclaimSwitchEnabled;
        RootSource source = RootSource::Default;
    };
    [[nodiscard]] ReclaimSwitchResolution resolve_reclaim_switch(std::string_view kind);

    // The two numbers of
    // the reclaim budget, same env > config.json > default precedence as the switches above. Binary
    // multiples (parse_byte_size: "250G" = 250 GiB) in the env var; a JSON number of bytes in config.json.
    // A value that does not parse at a tier is treated as unset there; 0 turns that check off.
    //   reclaim_budget_bytes    KAARNE_RECLAIM_BUDGET_BYTES    250 GiB: bytes under every census root
    //                                                         except evidence (ReclaimTick build_reclaim_budget)
    //   free_space_floor_bytes  KAARNE_FREE_SPACE_FLOOR_BYTES   60 GiB: free bytes the volumes of the build
    //                                                         root and of the database keep (FreeSpaceFloor.hpp)
    // Neither one deletes anything by itself: a deletion is still only a switched-on reclaim row.
    inline constexpr std::uint64_t kDefaultReclaimBudgetBytes = 250ULL * 1024 * 1024 * 1024;
    inline constexpr std::uint64_t kDefaultFreeSpaceFloorBytes = 60ULL * 1024 * 1024 * 1024;
    [[nodiscard]] std::string reclaim_budget_env_var_name();     // KAARNE_RECLAIM_BUDGET_BYTES
    [[nodiscard]] std::string reclaim_budget_config_key();       // "reclaim_budget_bytes"
    [[nodiscard]] std::string free_space_floor_env_var_name();   // KAARNE_FREE_SPACE_FLOOR_BYTES
    [[nodiscard]] std::string free_space_floor_config_key();     // "free_space_floor_bytes"
    struct ReclaimByteSettingResolution
    {
        std::uint64_t bytes = 0;
        RootSource source = RootSource::Default;
    };
    [[nodiscard]] ReclaimByteSettingResolution resolve_reclaim_budget_bytes();
    [[nodiscard]] ReclaimByteSettingResolution resolve_free_space_floor_bytes();

    // resume_agents_at_startup: at daemon startup,
    // every local agent row the startup reconcile finds 'running' with its
    // process gone (pid dead, or pid reused) is respawned with the harness
    // resume path under the SAME session row (Server::run_startup_resumes).
    // Default TRUE. env KAARNE_RESUME_AGENTS_AT_STARTUP ("true"/"false"/"1"/
    // "0") > config.json's own resume_agents_at_startup (a JSON boolean) >
    // true. A present-but-unparseable value at either tier is treated as
    // unset. Read once per daemon start (no setter: edit config.json).
    inline constexpr bool kDefaultResumeAgentsAtStartup = true;
    [[nodiscard]] std::string resume_agents_at_startup_env_var_name(); // KAARNE_RESUME_AGENTS_AT_STARTUP
    [[nodiscard]] std::string resume_agents_at_startup_config_key();   // "resume_agents_at_startup"
    struct ResumeAgentsAtStartupResolution
    {
        bool value = kDefaultResumeAgentsAtStartup;
        RootSource source = RootSource::Default;
    };
    [[nodiscard]] ResumeAgentsAtStartupResolution resolve_resume_agents_at_startup();

    // agent_host_backend: which agent-session launches run under
    // kaarne-agent-host (the host owns the harness child, the daemon is its
    // client) instead of the daemon's own stdio pipes.
    //   off  every launch on stdio (today)
    //   new  FRESH launches on the host; a resume/restart of an existing row
    //        stays on stdio
    //   all  fresh launches AND resume/restart on the host
    // Hosts that already exist are always adopted at reconcile whatever the
    // switch says -- it gates NEW launches only. env
    // KAARNE_AGENT_HOST_BACKEND > config.json's agent_host_backend (a JSON
    // string) > kDefaultAgentHostBackend; case-insensitive; a present but
    // unknown value at either tier is treated as unset. Read at each
    // agent-session spawn (no setter: edit config.json). The default flips
    // only by a deliberate one-line commit, never by a timer.
    enum class AgentHostBackend
    {
        Off,
        New,
        All,
    };
    inline constexpr AgentHostBackend kDefaultAgentHostBackend = AgentHostBackend::Off;
    [[nodiscard]] std::string agent_host_backend_env_var_name(); // KAARNE_AGENT_HOST_BACKEND
    [[nodiscard]] std::string agent_host_backend_config_key();   // "agent_host_backend"
    // "off" | "new" | "all"
    [[nodiscard]] std::string agent_host_backend_label(AgentHostBackend backend);
    // nullopt for anything but off/new/all (any case, surrounding blanks ignored).
    [[nodiscard]] std::optional<AgentHostBackend> parse_agent_host_backend(std::string_view raw);
    struct AgentHostBackendResolution
    {
        AgentHostBackend value = kDefaultAgentHostBackend;
        RootSource source = RootSource::Default;
    };
    [[nodiscard]] AgentHostBackendResolution resolve_agent_host_backend();

    // The two per-host limits the
    // daemon puts in every LaunchSpec (AgentHostClient::launch):
    //   agent_host_idle_ttl_hours -- default 24, 1..168: how long a host with no client attached waits
    //                                before it exits (LaunchSpec::idle_ttl_seconds = hours * 3600).
    //   agent_host_spool_cap_mb   -- default 256, 16..4096: unacked spool bytes before the host stops
    //                                reading the child (LaunchSpec::spool_cap_bytes = MiB * 1048576).
    // env KAARNE_AGENT_HOST_IDLE_TTL_HOURS / KAARNE_AGENT_HOST_SPOOL_CAP_MB > config.json (a JSON integer) >
    // default. A present value that is not a whole number or lies outside the range is REFUSED for that
    // tier (never clamped, never honoured): the next tier decides, and the reason is recorded in
    // `refused` for the caller to log. Read at each launch (no setter: edit config.json).
    inline constexpr int kDefaultAgentHostIdleTtlHours = 24;
    inline constexpr int kMinAgentHostIdleTtlHours = 1;
    inline constexpr int kMaxAgentHostIdleTtlHours = 168;
    inline constexpr int kDefaultAgentHostSpoolCapMb = 256;
    inline constexpr int kMinAgentHostSpoolCapMb = 16;
    inline constexpr int kMaxAgentHostSpoolCapMb = 4096;
    [[nodiscard]] std::string agent_host_idle_ttl_hours_env_var_name(); // KAARNE_AGENT_HOST_IDLE_TTL_HOURS
    [[nodiscard]] std::string agent_host_idle_ttl_hours_config_key();   // "agent_host_idle_ttl_hours"
    [[nodiscard]] std::string agent_host_spool_cap_mb_env_var_name();   // KAARNE_AGENT_HOST_SPOOL_CAP_MB
    [[nodiscard]] std::string agent_host_spool_cap_mb_config_key();     // "agent_host_spool_cap_mb"
    struct AgentHostLimitResolution
    {
        int value = 0;
        RootSource source = RootSource::Default;
        std::vector<std::string> refused; // one line per refused tier value ("<where> <raw> refused: <rule>")
    };
    [[nodiscard]] AgentHostLimitResolution resolve_agent_host_idle_ttl_hours();
    [[nodiscard]] AgentHostLimitResolution resolve_agent_host_spool_cap_mb();

    // `kaarne --set-session-reap-hours <H>` -- persists session_reap_after_
    // hours; Error (nothing written) on an unparseable value or one
    // validate_reap_after_hours (below) refuses (< 24, not whole, > max).
    // 0 is no longer accepted here (off = the enabled flag);
    // a 0 ALREADY stored by an older build still resolves to 0 = off.
    [[nodiscard]] std::expected<int, Error> set_session_reap_after_hours(const std::string& raw_value);

    // ---------------------------------------------------------------
    // The reaping schedule, adjustable from the
    // dashboard (PUT /api/instance/reap-settings) and the CLI alike. The
    // rule: a reap AGE below 24h is rejected by the server, while the
    // interval at which the reap RUNS may be shorter than 24h.
    //
    // Five settings, the dashboard's three groups; existing keys reused:
    //   worktrees: session_reap_enabled + session_reap_after_hours (above)
    //   builds:    build_reap ("auto"|"manual", above) + build_reap_after_hours
    //   schedule:  reap_run_interval_hours
    //
    // ONE validator per kind -- every writer (the CLI setters here and the
    // admin PUT route) calls these, never a second copy of the bounds.
    // ---------------------------------------------------------------
    inline constexpr int kMinReapAfterHours = 24;     // the floor: nothing younger than a day
    inline constexpr int kMaxReapAfterHours = 8760;   // one year -- a typo guard, not a policy
    inline constexpr double kMinReapRunIntervalHours = 0.25;  // 15 min: below that the sweep is a busy loop
    inline constexpr double kMaxReapRunIntervalHours = 168.0; // one week
    inline constexpr double kDefaultReapRunIntervalHours = 24.0; // the old kWorktreeReapInterval
    inline constexpr int kDefaultBuildReapAfterHours = 24;

    // Shared validator for every *_after_hours reap setting: refuses (Error,
    // message names the rule) anything below kMinReapAfterHours (so 23.99
    // and 0 are refused), above kMaxReapAfterHours, non-finite, or not a
    // whole number of hours; returns the whole hour count otherwise.
    // `setting` names the field in the message ("worktree_reap_after_hours").
    [[nodiscard]] std::expected<int, Error> validate_reap_after_hours(double hours, const std::string& setting);
    // Shared validator for reap_run_interval_hours: finite and inside
    // [kMinReapRunIntervalHours, kMaxReapRunIntervalHours] (fractions allowed:
    // 0.5 = every 30 min); Error otherwise.
    [[nodiscard]] std::expected<double, Error> validate_reap_run_interval_hours(double hours);
    // Decimal-number parser for the CLI/env tier ("24", "0.5", " 36 ");
    // std::nullopt for empty, trailing garbage, NaN/inf.
    [[nodiscard]] std::optional<double> parse_hours(const std::string& text);
    // The one way an hour count is printed by the CLI (`--show-roots`,
    // `--set-reap-interval`'s echo): std::to_chars' shortest round-trip form
    // ("24", "0.5", "0.25"), independent of any stream's flags/precision/
    // locale. Gate: a bare `std::cout << double` printed
    // "24.000000" once something earlier in the process (doctest's `-d`
    // duration line) had left std::cout in std::fixed/setprecision(6).
    [[nodiscard]] std::string format_hours(double hours);

    [[nodiscard]] std::string build_reap_after_hours_env_var_name();    // KAARNE_BUILD_REAP_AFTER_HOURS
    [[nodiscard]] std::string build_reap_after_hours_config_key();      // "build_reap_after_hours"
    [[nodiscard]] std::string reap_run_interval_hours_env_var_name();   // KAARNE_REAP_RUN_INTERVAL_HOURS
    [[nodiscard]] std::string reap_run_interval_hours_config_key();     // "reap_run_interval_hours"

    struct BuildReapAfterHoursResolution
    {
        int hours = kDefaultBuildReapAfterHours;
        RootSource source = RootSource::Default;
    };
    struct ReapRunIntervalResolution
    {
        double hours = kDefaultReapRunIntervalHours;
        RootSource source = RootSource::Default;
    };

    // env > config.json > default; a present value validate_reap_after_
    // hours refuses (e.g. a hand-edited 12) is treated as unset for that
    // tier -- never clamped, never honoured below the floor.
    [[nodiscard]] BuildReapAfterHoursResolution resolve_build_reap_after_hours();
    // env > config.json (a JSON number, integer or decimal) > 24; a value
    // outside the interval bounds is treated as unset for that tier.
    [[nodiscard]] ReapRunIntervalResolution resolve_reap_run_interval_hours();
    // The interval as a duration (whole seconds, never below 900 s).
    [[nodiscard]] std::chrono::seconds reap_run_interval();

    // `kaarne --set-build-reap-hours <H>` / `kaarne --set-reap-interval <H>` --
    // parse, validate with the shared validator, persist; Error (nothing
    // written) otherwise.
    [[nodiscard]] std::expected<int, Error> set_build_reap_after_hours(const std::string& raw_value);
    [[nodiscard]] std::expected<double, Error> set_reap_run_interval_hours(const std::string& raw_value);

    // The directory indexer's two admin budgets, same env > config.json >
    // default precedence as every setting above:
    //   index_max_depth            -- default 32, range 1..256: the ceiling an
    //                                 explicit `maxDepth` may not exceed.
    //   index_walk_budget_entries  -- default 200000, range 1000..10000000:
    //                                 directory entries ONE walk may visit
    //                                 before it stops (walk_budget_exceeded).
    // A present-but-unparseable or out-of-range value at either tier is
    // treated as unset (falls to the next tier), never clamped.
    inline constexpr int kDefaultIndexMaxDepth = 32;
    inline constexpr int kMinIndexMaxDepth = 1;
    inline constexpr int kMaxIndexMaxDepth = 256;
    inline constexpr int kDefaultIndexWalkBudgetEntries = 200000;
    inline constexpr int kMinIndexWalkBudgetEntries = 1000;
    inline constexpr int kMaxIndexWalkBudgetEntries = 10000000;

    [[nodiscard]] std::string index_max_depth_env_var_name();           // KAARNE_INDEX_MAX_DEPTH
    [[nodiscard]] std::string index_max_depth_config_key();             // "index_max_depth"
    [[nodiscard]] std::string index_walk_budget_entries_env_var_name(); // KAARNE_INDEX_WALK_BUDGET_ENTRIES
    [[nodiscard]] std::string index_walk_budget_entries_config_key();   // "index_walk_budget_entries"

    struct IndexMaxDepthResolution
    {
        int value = kDefaultIndexMaxDepth;
        RootSource source = RootSource::Default;
    };
    struct IndexWalkBudgetResolution
    {
        int value = kDefaultIndexWalkBudgetEntries;
        RootSource source = RootSource::Default;
    };

    [[nodiscard]] IndexMaxDepthResolution resolve_index_max_depth();
    [[nodiscard]] IndexWalkBudgetResolution resolve_index_walk_budget_entries();

    // `kaarne --set-index-max-depth <N>` / `--set-index-walk-budget <N>` --
    // persist the config.json key; Error (nothing written) when the value
    // is not a plain integer inside the setting's range.
    [[nodiscard]] std::expected<int, Error> set_index_max_depth(const std::string& raw_value);
    [[nodiscard]] std::expected<int, Error> set_index_walk_budget_entries(const std::string& raw_value);

    // The
    // quick-chat / no-repo scratch directories under central_quick_chat_root()
    // (one per session, never a worktree, so the worktree reaper above never
    // enumerates them). Same env > config.json > default precedence:
    //   quick_chat_scratch_reap_days -- default 7; a scratch dir whose owning
    //                                   sessions have ALL been terminal this
    //                                   many days (or that no session row owns
    //                                   at all) is reapable. 0 = the daemon's
    //                                   automatic startup sweep + daily tick
    //                                   do nothing. The automatic sweep ALSO
    //                                   requires session_reap_enabled (the
    //                                   user's one opt-in for every
    //                                   unattended reaper); the user-run
    //                                   `kaarne --reap-quick-chat` ignores
    //                                   both (defaults to 7 when this is 0)
    //                                   and needs an explicit --confirm-delete
    //                                   for a real pass.
    // Config surface: KAARNE_QUICK_CHAT_SCRATCH_REAP_DAYS or config.json's
    // "quick_chat_scratch_reap_days" (plain non-negative integer; a present-
    // but-unparseable value is treated as unset). No setter verb.
    inline constexpr int kDefaultQuickChatScratchReapDays = 7;
    [[nodiscard]] std::string quick_chat_scratch_reap_days_env_var_name();   // KAARNE_QUICK_CHAT_SCRATCH_REAP_DAYS
    [[nodiscard]] std::string quick_chat_scratch_reap_days_config_key();     // "quick_chat_scratch_reap_days"
    struct QuickChatScratchReapDaysResolution
    {
        int days = kDefaultQuickChatScratchReapDays;
        RootSource source = RootSource::Default;
    };
    [[nodiscard]] QuickChatScratchReapDaysResolution resolve_quick_chat_scratch_reap_days();

    // How
    // many days a SUPERSEDED memory is kept without surfacing before the
    // hourly retention sweep (Storage/MemoryRetention.hpp, run from the
    // dashboard process's periodic-backup thread) purges it to a tombstone.
    // 0 = keep forever (the sweep does nothing). Re-read every tick, no
    // restart. env (KAARNE_MEMORY_SUPERSEDED_RETENTION_DAYS, plain
    // non-negative integer) > config.json's NESTED key
    // {"memory": {"superseded_retention_days": N}} (documented as
    // memory.superseded_retention_days, docs/config.md) > 28. A present-but-
    // unparseable or negative value at a tier is treated as unset (falls
    // through); a value above kMaxSupersededRetentionDays is clamped to it
    // (a huge number means "keep", never "purge sooner"). No setter verb:
    // config.json or the env var.
    inline constexpr int kDefaultSupersededRetentionDaysSetting = 28;
    inline constexpr int kMaxSupersededRetentionDays = 36500;
    [[nodiscard]] std::string superseded_retention_days_env_var_name(); // KAARNE_MEMORY_SUPERSEDED_RETENTION_DAYS
    [[nodiscard]] std::string superseded_retention_days_config_key();   // "memory.superseded_retention_days" (nested object path)
    struct SupersededRetentionDaysResolution
    {
        int days = kDefaultSupersededRetentionDaysSetting;
        RootSource source = RootSource::Default;
    };
    [[nodiscard]] SupersededRetentionDaysResolution resolve_superseded_retention_days();

    // The setter the reap-settings route's
    // quickChatScratchReapDays field writes through: parse_worktree_cap's plain non-negative
    // integer (0 = off), persisted into config.json; Error (nothing written) otherwise.
    [[nodiscard]] std::expected<int, Error> set_quick_chat_scratch_reap_days(const std::string& raw_value);

    // Whether a periodic thread that
    // has stopped ticking should stop the daemon (the user decides
    // whether hang -> exit; default OFF). 0 = off: the hang watchdog
    // only logs `periodic STALLED` and takes a dump. N > 0: once a
    // tripwire slot has been stale for more than max(its own limit, N
    // seconds), the watchdog calls the http daemon's own shutdown source
    // (main.cpp request_daemon_stop) with reason=hang, so the record ends
    // in a `stopped transport=http reason=hang` line instead of silence.
    // env (KAARNE_HANG_EXIT_AFTER_SECONDS, plain non-negative integer) >
    // config.json's own hang_exit_after_seconds > 0. A present-but-
    // unparseable value at either tier is treated as unset (never a
    // silent guess), same fail-closed stance as every setting here. No
    // setter/CLI yet (same as census_pause_during_gate) -- config.json or
    // the env var.
    inline constexpr int kDefaultHangExitAfterSeconds = 0; // OFF

    [[nodiscard]] std::string hang_exit_after_seconds_env_var_name(); // KAARNE_HANG_EXIT_AFTER_SECONDS
    [[nodiscard]] std::string hang_exit_after_seconds_config_key();   // "hang_exit_after_seconds"

    struct HangExitAfterResolution
    {
        int seconds = kDefaultHangExitAfterSeconds;
        RootSource source = RootSource::Default;
    };

    [[nodiscard]] HangExitAfterResolution resolve_hang_exit_after_seconds();

    // Worktree.cpp's own
    // sccache server port constant was a bare compile-time constant ("4227"),
    // so no test could ever pin an isolated port and exercise
    // cache_stats()/provision_worktree() end-to-end with a real fork
    // binary without risking a probe/restart of the actual shared
    // port-4227 server. Same env > config.json > default precedence, same
    // config.json file, as every other setting in this header --
    // Worktree.cpp's sccache_environment() (the one shared derivation
    // every consumer -- write_cmake_user_presets, generate_kaarne_build_
    // bat/.sh, cache_stats, provision_worktree's own direct
    // ensure_kaarne_sccache_server call -- ultimately reads
    // SCCACHE_SERVER_PORT from) now calls resolve_sccache_server_port()
    // instead of reading a constant. No setter exists (same as
    // census_pause_during_gate above) -- there is no `kaarne --set-*` CLI
    // surface for this yet; a test that wants the Config tier writes
    // sccache_server_port into config.json directly, the same way
    // resolve_census_pause_during_gate's own tests do.
    inline constexpr int kDefaultSccacheServerPort = 4227;

    [[nodiscard]] std::string sccache_server_port_env_var_name(); // KAARNE_SCCACHE_SERVER_PORT
    [[nodiscard]] std::string sccache_server_port_config_key();   // "sccache_server_port"

    struct SccacheServerPortResolution
    {
        int port = kDefaultSccacheServerPort;
        RootSource source = RootSource::Default;
    };

    // A valid TCP port only -- plain base-10 integer, 1..65535 inclusive
    // (0 and anything above the 16-bit port range fails closed, same
    // "never silently clamp a typo into some other number" stance as
    // parse_worktree_cap/parse_byte_size). No K/M/G/T suffix vocabulary --
    // this is a port number, not a byte size or an unbounded count.
    [[nodiscard]] std::optional<int> parse_sccache_server_port(const std::string& text);

    // env (KAARNE_SCCACHE_SERVER_PORT, parsed via parse_sccache_server_port
    // -- present but unparseable is treated as unset, falling through) >
    // config.json's own sccache_server_port (a JSON number; a present-but-
    // out-of-range/non-numeric field is likewise treated as unset) >
    // kDefaultSccacheServerPort (4227).
    [[nodiscard]] SccacheServerPortResolution resolve_sccache_server_port();

    // The two per-repo concurrency caps Orchestrator::
    // BuildJobScheduler (BuildJobScheduler.hpp, same directory) enforces
    // before ever spawning a subprocess for a queued `build` job
    // (ToolsBuild.cpp). Same env > config.json > default precedence, same
    // config.json file (roots_config_path()), as every other setting in
    // this header. test_concurrency (default 1: one full
    // suite at a time) bounds how many `test` jobs for the SAME
    // repo may be RUNNING at once; build_concurrency (default 2: 2-4 live workers, ninja
    // already saturates every core) bounds configure|build|all
    // jobs for the SAME repo, entirely independently of test_concurrency
    // (a `test` job never queues behind a `build` job, even for the same
    // repo -- BuildJobScheduler keys its buckets by (class, repo) pair,
    // never repo alone). Unlike max_worktrees_per_repo, neither knob has a
    // "0 means unlimited" special case -- a concurrency cap of 0 would
    // mean NOTHING for that repo/class ever runs, which is never a real
    // operator intent, only a typo; parse_concurrency below fails closed
    // on it exactly like every other out-of-range value this file
    // rejects.
    inline constexpr int kDefaultTestConcurrency = 1;
    inline constexpr int kDefaultBuildConcurrency = 2;

    [[nodiscard]] std::string test_concurrency_env_var_name();  // KAARNE_TEST_CONCURRENCY
    [[nodiscard]] std::string build_concurrency_env_var_name(); // KAARNE_BUILD_CONCURRENCY
    [[nodiscard]] std::string test_concurrency_config_key();    // "test_concurrency"
    [[nodiscard]] std::string build_concurrency_config_key();   // "build_concurrency"

    struct ConcurrencyResolution
    {
        int value = kDefaultTestConcurrency; // each resolve_* function below substitutes its own real default
        RootSource source = RootSource::Default;
    };

    // A plain base-10 integer, >= 1 only -- no K/M/G/T suffix vocabulary
    // (this is a worker-SLOT count, same lexer shape as parse_worktree_
    // cap's own digit-only scan, just without that function's "0 is a
    // valid, meaningful unlimited" carve-out). std::nullopt for anything
    // else: empty, "0", negative, a leading '+', any non-digit character,
    // or a value that overflows int -- fails closed, same "never silently
    // clamp a typo into some other number" stance as every other parser
    // in this file.
    [[nodiscard]] std::optional<int> parse_concurrency(const std::string& text);

    // env (KAARNE_TEST_CONCURRENCY, parsed via parse_concurrency -- present
    // but unparseable/zero is treated as unset, falling through to
    // config.json/default rather than silently resolving to 0) >
    // config.json's own test_concurrency (a JSON number; a present-but-
    // non-numeric or non-positive field is likewise treated as unset) >
    // kDefaultTestConcurrency (1).
    [[nodiscard]] ConcurrencyResolution resolve_test_concurrency();

    // Same precedence/fail-closed shape as resolve_test_concurrency,
    // against KAARNE_BUILD_CONCURRENCY / build_concurrency /
    // kDefaultBuildConcurrency (2).
    [[nodiscard]] ConcurrencyResolution resolve_build_concurrency();

    // The cap for `build action=webtest`
    // jobs (BuildJobClass::Web), independent of test_concurrency and
    // build_concurrency. Same env > config.json > default precedence and
    // fail-closed parse: KAARNE_WEB_TEST_CONCURRENCY / web_test_concurrency /
    // kDefaultWebTestConcurrency (2). Web jobs take no gate lock.
    // The cap is MACHINE-WIDE -- one constant scheduler
    // bucket in this daemon, and `web-slot-<i>` files in
    // BuildJobRegistry.hpp's web_slot_dir() across daemons, shared with the
    // `web` phase of test/all/scoped jobs.
    inline constexpr int kDefaultWebTestConcurrency = 2;
    [[nodiscard]] std::string web_test_concurrency_env_var_name();  // KAARNE_WEB_TEST_CONCURRENCY
    [[nodiscard]] std::string web_test_concurrency_config_key();    // "web_test_concurrency"
    [[nodiscard]] ConcurrencyResolution resolve_web_test_concurrency();

    // How many phased
    // test jobs may run their CONCURRENT-SAFE phase at once, MACHINE-WIDE
    // (the slot count of BuildJobRegistry.hpp's gate_slot_dir; the
    // exclusive phase still takes the one gate lock).
    // Default 4 (16 cores / 32 threads). Same env > config.json >
    // default precedence and fail-closed parse as the two knobs above:
    // KAARNE_TEST_CONCURRENCY_CONCURRENT / test_concurrency_concurrent.
    // No `--set-...` CLI verb yet (AdminCli is outside that task's scope):
    // config.json or the env var set it.
    inline constexpr int kDefaultTestConcurrencyConcurrent = 4;
    [[nodiscard]] std::string test_concurrency_concurrent_env_var_name();
    [[nodiscard]] std::string test_concurrency_concurrent_config_key();
    [[nodiscard]] ConcurrencyResolution resolve_test_concurrency_concurrent();

    // `kaarne --set-test-concurrency <n>` -- parses `raw_value` via parse_
    // concurrency, persists the resulting slot count into config.json, and
    // returns it for the CLI to echo back. Rejects (Error) an unparseable
    // or non-positive `raw_value` without writing anything.
    [[nodiscard]] std::expected<int, Error> set_test_concurrency(const std::string& raw_value);

    // `kaarne --set-build-concurrency <n>` -- same shape as set_test_
    // concurrency, against build_concurrency_config_key().
    [[nodiscard]] std::expected<int, Error> set_build_concurrency(const std::string& raw_value);

    // The same parse_concurrency / config.json write
    // for web_test_concurrency and test_concurrency_concurrent (machine-wide gate slots), the two
    // knobs that had no setter; PUT /api/instance/build-settings writes through them.
    [[nodiscard]] std::expected<int, Error> set_web_test_concurrency(const std::string& raw_value);
    [[nodiscard]] std::expected<int, Error> set_test_concurrency_concurrent(const std::string& raw_value);

    // How many FINISHED (status done) runner jobs keep their
    // pre-job database copy (a 10 GB file each on the real database): when a job finishes, the copies of
    // done jobs older than the newest this-many are deleted (Storage/JobStore.hpp prune rule). A failed,
    // interrupted or running job's copy is never touched. Same env > config.json > default precedence and
    // fail-closed parse as the knobs above (>= 1; a present-but-invalid value is treated as unset):
    // KAARNE_JOB_BACKUP_KEEP / job_backup_keep / kDefaultJobBackupKeep. config.json or the env var set it.
    inline constexpr int kDefaultJobBackupKeep = 2;
    [[nodiscard]] std::string job_backup_keep_env_var_name();  // KAARNE_JOB_BACKUP_KEEP
    [[nodiscard]] std::string job_backup_keep_config_key();    // "job_backup_keep"
    [[nodiscard]] ConcurrencyResolution resolve_job_backup_keep();

    // The
    // ONE machine-wide test-gate lock directory, shared by BOTH gate
    // mechanisms: the manual GATE PROTOCOL (`mkdir <dir>` ... `rm -rf
    // <dir>`) and a `build action=test|all` job (ToolsBuild.cpp,
    // which mkdirs this same dir before spawning and removes it on exit --
    // see BuildJobRegistry.hpp's own gate-lock section). Same env >
    // config.json > default precedence and the same config.json file as
    // every other setting in this header:
    //     KAARNE_GATE_LOCK_DIR  >  config.json "gate_lock_dir"  >
    //     build_root() / ".gate-lock"
    // The default deliberately DERIVES from the build root rather than
    // being a hardcoded absolute path: on the production machine the
    // default is exactly the <production build root>/.gate-lock every
    // manual runner already uses, while a test process (whose
    // GATE PROTOCOL export line / ScopedBuildRootEnv points KAARNE_BUILD_
    // ROOT at a scratch dir) resolves to a scratch gate dir by construction
    // -- no test can ever contend on (or remove) the real one, and a gate
    // run's own stub `test` jobs never wait on the very lock the gate
    // runner itself is holding. The leaf carries no product name and stays
    // ".gate-lock" through the rename on purpose: a renamed leaf
    // would let an old and a new binary hold "the" machine-wide gate at the
    // same time. Worktree.cpp's census_gate_lock_present()
    // still checks build_root()/.gate-lock directly (outside this task's
    // file scope) -- identical unless KAARNE_GATE_LOCK_DIR/gate_lock_dir
    // is set to something else.
    inline constexpr std::string_view kGateLockDirName = ".gate-lock";
    [[nodiscard]] std::string gate_lock_dir_env_var_name(); // KAARNE_GATE_LOCK_DIR
    [[nodiscard]] std::string gate_lock_dir_config_key();   // "gate_lock_dir"

    // An empty env value / empty or non-string config value is treated as
    // unset (falls through), same stance as resolve_root_with_source.
    [[nodiscard]] RootResolution resolve_gate_lock_dir();

    // ---------------------------------------------------------------
    // The `storage.*` config surface: which
    // database backend Kaarne stores its data in. Same env > config.json >
    // default precedence and the SAME config.json file as everything else
    // in this header. config.json shape:
    //     "storage": { "backend": "sqlite"|"postgres", "dsn": "...",
    //                  "schema": "kaarne_{project}",
    //                  "password_env": "KAARNE_STORAGE_PASSWORD",
    //                  "pool": { "readers": 4 } }
    // Env overrides: KAARNE_STORAGE_BACKEND, KAARNE_STORAGE_DSN,
    // KAARNE_STORAGE_SCHEMA.
    //
    // SECRETS: the password is NEVER a config key. `password_env` is the
    // NAME of the env var that holds it (default KAARNE_STORAGE_PASSWORD;
    // libpq's own PGPASSWORD/.pgpass also work); nothing in this module
    // ever reads that variable's value, prints it, or writes it anywhere.
    // `dsn` carries NO password either: set_storage refuses one, and every
    // display path goes through redact_storage_dsn.
    //
    // "sqlite" (the default, zero-config) is today's <root>/.kaarne/kaarne.db.
    // "postgres" is recognised and persistable (so the install wizard can
    // write it) but refused -- "not available in this build" -- by
    // storage_startup_line()/run_storage_check() until the driver lands.
    // ---------------------------------------------------------------
    enum class StorageBackend
    {
        Sqlite,
        Postgres,
    };

    inline constexpr int kDefaultStoragePoolReaders = 4;
    inline constexpr int kMaxStoragePoolReaders = 64;

    [[nodiscard]] std::string storage_backend_label(StorageBackend backend); // "sqlite" | "postgres"
    // Case-insensitive; std::nullopt for anything else (callers turn that into a NAMED error).
    [[nodiscard]] std::optional<StorageBackend> parse_storage_backend(const std::string& text);

    [[nodiscard]] std::string storage_backend_env_var_name();    // KAARNE_STORAGE_BACKEND
    [[nodiscard]] std::string storage_dsn_env_var_name();        // KAARNE_STORAGE_DSN
    [[nodiscard]] std::string storage_schema_env_var_name();     // KAARNE_STORAGE_SCHEMA
    [[nodiscard]] std::string storage_password_env_var_name();   // KAARNE_STORAGE_PASSWORD -- the DEFAULT name of the secret's env var
    [[nodiscard]] std::string storage_config_key();              // "storage" (the object)
    [[nodiscard]] std::string storage_backend_config_key();      // "backend"
    [[nodiscard]] std::string storage_dsn_config_key();          // "dsn"
    [[nodiscard]] std::string storage_schema_config_key();       // "schema"
    [[nodiscard]] std::string storage_password_env_config_key(); // "password_env"
    [[nodiscard]] std::string storage_pool_config_key();         // "pool"
    [[nodiscard]] std::string storage_pool_readers_config_key(); // "readers" (inside "pool")
    [[nodiscard]] std::string default_storage_schema();          // "kaarne_{project}"

    // The fully resolved storage settings, each with the tier it came from.
    struct StorageResolution
    {
        StorageBackend backend = StorageBackend::Sqlite;
        RootSource backend_source = RootSource::Default;
        std::optional<std::string> dsn; // raw -- NEVER print it, use redact_storage_dsn
        RootSource dsn_source = RootSource::Default;
        std::string schema;
        RootSource schema_source = RootSource::Default;
        std::string password_env; // a NAME, never a value
        RootSource password_env_source = RootSource::Default;
        int pool_readers = kDefaultStoragePoolReaders;
        RootSource pool_readers_source = RootSource::Default;
    };

    // An unrecognised `backend` value is a NAMED error, never a guess:
    // `raw_value` is what was found, `source` the tier it was found in.
    struct StorageConfigError
    {
        std::string message;
        std::string raw_value;
        RootSource source = RootSource::Default;
    };

    // env > config.json > default per field. backend: a present-but-unknown
    // value at either tier is a StorageConfigError (unlike the other
    // resolve_* functions here, which treat it as unset). Every other field
    // follows the file's usual tolerant stance (present-but-unusable =
    // unset for that tier).
    [[nodiscard]] std::expected<StorageResolution, StorageConfigError> resolve_storage_config();

    // The refusal text for a backend this build cannot serve (contains "not available in this build").
    [[nodiscard]] std::string storage_backend_unavailable_message(StorageBackend backend);

    // The values config.json holds for `storage` after a set_storage call
    // (config tier + defaults; the env tier is deliberately not applied).
    struct StoredStorageConfig
    {
        StorageBackend backend = StorageBackend::Sqlite;
        std::optional<std::string> dsn; // raw -- display via redact_storage_dsn
        std::string schema;
        std::string password_env;
        int pool_readers = kDefaultStoragePoolReaders;
    };

    // True when a libpq keyword/value DSN (`password=...`) or a URI DSN
    // (`postgresql://user:secret@host/db`, `?password=`) carries a password.
    [[nodiscard]] bool storage_dsn_carries_password(const std::string& dsn);
    // The DSN with any password replaced by "***" -- the only form that may be displayed.
    [[nodiscard]] std::string redact_storage_dsn(const std::string& dsn);
    // A syntactically valid environment variable NAME ([A-Za-z_][A-Za-z0-9_]*).
    [[nodiscard]] bool is_valid_env_var_name(const std::string& text);

    // `kaarne --set-storage <backend> [--dsn ...] [--schema ...] [--password-env NAME]
    // [--pool-readers N]` -- validates everything BEFORE writing (Error, nothing
    // written, on: an unknown backend (named), a dsn carrying a password, a
    // malformed schema or env var name, pool readers outside 0..64), then merges the
    // passed fields into config.json's "storage" object (omitted fields are left
    // untouched; an EMPTY --dsn/--schema clears that key back to its default; keys
    // this module does not know survive). Writing backend=postgres is allowed.
    [[nodiscard]] std::expected<StoredStorageConfig, Error> set_storage(
        const std::string& raw_backend, std::optional<std::string> dsn, std::optional<std::string> schema,
        std::optional<std::string> password_env, std::optional<std::string> pool_readers);

    // The daemon-startup line `storage backend=<b> source=<s>` (e.g. "storage
    // backend=sqlite source=default"), or the Error startup must refuse with: an
    // unknown backend (named) or a backend this build cannot serve (postgres:
    // "not available in this build"). Never contains a dsn or a secret.
    [[nodiscard]] std::expected<std::string, Error> storage_startup_line();

    // ---------------------------------------------------------------
    // `storage.backup.*`:
    // backups are optional, per-driver and user-controlled. config.json:
    //     "storage": { ..., "backup": { "enabled": true, "interval_minutes": 60,
    //                  "keep": 3, "dir": "...", "quiet_while_gate": true,
    //                  "command": "" } }
    // env > config.json > default per key (env KAARNE_STORAGE_BACKUP_ENABLED,
    // _INTERVAL_MINUTES, _KEEP, _DIR, _QUIET_WHILE_GATE, _COMMAND). A present-
    // but-unusable value at a tier is treated as unset for that tier (the
    // file's usual tolerant stance); the setter refuses it instead.
    //   enabled          -- the TIMER. Default true on sqlite (the built-in
    //                       online copy), false on postgres (no built-in copy:
    //                       "handled by your database server"). Back up now
    //                       runs regardless.
    //   interval_minutes -- 1..10080; the next timer run is this long after the
    //                       previous run ENDED.
    //   keep             -- 0..1000 newest kaarne.db.backup-*.bak kept in `dir`,
    //                       0 = all. Older copies are pruned only after the new
    //                       copy passed PRAGMA integrity_check.
    //   dir              -- default per kBackupDirDefault below: <database
    //                       dir>/backups, where every copy before this task went.
    //                       A
    //                       relative value is resolved against the same base.
    //   quiet_while_gate -- true: a TIMER run does not start while the machine-
    //                       wide gate lock is held (a capped
    //                       deferral); false: no deferral.
    //   command          -- optional, both drivers: one shell command line run
    //                       after the built-in copy (or alone, on postgres); its
    //                       exit code and output tail are the run's command
    //                       status. Up to 4096 characters, no line breaks.
    // ---------------------------------------------------------------
    inline constexpr int kDefaultBackupIntervalMinutes = 60;
    inline constexpr int kMinBackupIntervalMinutes = 1;
    inline constexpr int kMaxBackupIntervalMinutes = 10080; // one week
    inline constexpr int kDefaultBackupKeep = 3;
    inline constexpr int kMaxBackupKeep = 1000;
    inline constexpr bool kDefaultBackupQuietWhileGate = true;
    inline constexpr std::size_t kMaxBackupCommandLength = 4096;

    [[nodiscard]] std::string storage_backup_config_key(); // "backup" (inside "storage")
    // The six keys, in this order everywhere: enabled, interval_minutes, keep, dir, quiet_while_gate, command.
    enum class BackupSettingKey
    {
        Enabled,
        IntervalMinutes,
        Keep,
        Dir,
        QuietWhileGate,
        Command,
    };
    [[nodiscard]] std::string backup_setting_config_key(BackupSettingKey key); // "enabled", "interval_minutes", ...
    [[nodiscard]] std::string backup_setting_env_var_name(BackupSettingKey key); // KAARNE_STORAGE_BACKUP_ENABLED, ...

    // The built-in copy this backend offers: "sqlite-online-copy" or "none".
    [[nodiscard]] bool storage_backend_has_builtin_backup(StorageBackend backend);
    [[nodiscard]] std::string storage_builtin_backup_label(StorageBackend backend);
    // The honest refusal text for a backend without a built-in copy (names the backend and the command key).
    [[nodiscard]] std::string storage_builtin_backup_refusal(StorageBackend backend);

    struct BackupSettingsResolution
    {
        StorageBackend backend = StorageBackend::Sqlite; // sqlite when storage.backend itself is unresolvable
        bool builtin_supported = true;
        bool enabled = true;
        RootSource enabled_source = RootSource::Default;
        bool enabled_default = true; // depends on the backend
        int interval_minutes = kDefaultBackupIntervalMinutes;
        RootSource interval_minutes_source = RootSource::Default;
        int keep = kDefaultBackupKeep;
        RootSource keep_source = RootSource::Default;
        std::string dir;         // absolute, UTF-8
        RootSource dir_source = RootSource::Default;
        std::string default_dir; // <base per kBackupDirDefault>/backups, absolute, UTF-8
        bool quiet_while_gate = kDefaultBackupQuietWhileGate;
        RootSource quiet_while_gate_source = RootSource::Default;
        std::string command;
        RootSource command_source = RootSource::Default;
    };

    // Where an unset storage.backup.dir points -- and what a relative one is resolved against.
    //   KaarneHome   -- <KAARNE_HOME>/backups (kaarne_home_dir())
    //   DatabaseDir -- <database dir>/backups (where every copy used to go)
    enum class BackupDirDefault
    {
        KaarneHome,
        DatabaseDir,
    };
    // THE one-line switch for the default location.
    // Option B, the database's own directory -- copies stay where they always were and on the
    // database's drive. Both values stay covered by the tests.
    inline constexpr BackupDirDefault kBackupDirDefault = BackupDirDefault::DatabaseDir;
    // The absolute base directory `which` names for `database_path` ("backups" is appended to it).
    [[nodiscard]] std::filesystem::path backup_dir_base(BackupDirDefault which, const std::string& database_path);

    // `database_path` is the sqlite file the backups are taken of (Server::create's own path).
    [[nodiscard]] BackupSettingsResolution resolve_backup_settings(
        const std::string& database_path, BackupDirDefault dir_default = kBackupDirDefault);
    // The same, for the database the daemon would open (resolve_database_path_from_env).
    [[nodiscard]] BackupSettingsResolution resolve_backup_settings();

    // A sparse change set (the PUT route / a future CLI verb). An EMPTY dir or command clears the key
    // back to its default.
    struct BackupSettingsUpdate
    {
        std::optional<bool> enabled;
        std::optional<int> interval_minutes;
        std::optional<int> keep;
        std::optional<std::string> dir;
        std::optional<bool> quiet_while_gate;
        std::optional<std::string> command;
    };
    struct BackupSettingsError
    {
        BackupSettingKey key = BackupSettingKey::Enabled;
        std::string message;
        bool io = false; // config.json could not be written (not a bad value)
    };
    // Every present field checked; the first bad one is returned (nothing is written by this call).
    [[nodiscard]] std::expected<void, BackupSettingsError> validate_backup_settings_update(const BackupSettingsUpdate& update);
    // validate_backup_settings_update, then ONE config.json write merging the present fields into
    // storage.backup (keys this module does not know survive). A refusal writes nothing.
    [[nodiscard]] std::expected<void, BackupSettingsError> set_backup_settings(const BackupSettingsUpdate& update);

    // `kaarne storage check` / GET /api/storage -- the ONE validation entry point.
    struct StorageFeatures
    {
        bool fts = false;
        bool returning = false;
        bool online_backup = false;
        bool read_pool = false;
    };
    // Where a non-sqlite backend points, for display -- host / port / database
    // taken from the DSN with its userinfo and every query parameter dropped, the schema, and the NAME of
    // the password env var (never a value, never the DSN text).
    struct StorageConnection
    {
        std::optional<std::string> host;
        std::optional<std::string> port;
        std::optional<std::string> database;
        std::string schema;
        std::string password_env;
        std::string dsn_source; // env | config | default (default = no dsn set)
        bool dsn_set = false;
    };
    // host/port/database of a postgres DSN (URI or keyword/value form); any field it does not carry stays unset.
    // Credentials never enter the result.
    [[nodiscard]] StorageConnection storage_connection_from_dsn(const std::string& dsn);
    struct StorageCheck
    {
        std::string backend; // label; on an unknown-backend error the offending raw value
        std::string source;  // env | config | default
        bool reachable = false;
        std::optional<std::string> server_version;
        std::optional<int> schema_version;
        StorageFeatures features;
        bool writable = false;
        std::optional<std::string> path;  // sqlite only: the absolute database file
        std::optional<std::string> error; // set on refusal/failure (reachable is then false)
        // The effective storage.backup.* values, present whenever
        // storage.backend itself resolved (also for a refused postgres, whose built-in copy is "none").
        std::optional<BackupSettingsResolution> backup;
        // Present for a non-sqlite backend only (sqlite has `path`).
        std::optional<StorageConnection> connection;
    };
    // Checks the sqlite file the daemon would open (resolve_database_path) without ever
    // creating it: a missing file is reachable when its directory is writable (schema_version 0).
    [[nodiscard]] StorageCheck run_storage_check();
    // The server (non-sqlite) half of run_storage_check on an OPEN connection: version, standby
    // (writable=false + error) and whether the schema exists (absent = schema_version 0), all from
    // Connection::server_probe(). `check` arrives with backend/source/connection filled. Public so a test can
    // inject the probe through a stand-in driver.
    [[nodiscard]] StorageCheck storage_check_from_server(StorageCheck check, Storage::Database& db);
    // Stable key order: backend, source, reachable, server_version, schema_version,
    // features{fts,returning,online_backup,read_pool}, writable, path (sqlite),
    // backup{builtin, enabled, interval_minutes, keep, dir, quiet_while_gate, command} (each but builtin
    // {value, source}; command shows {set, source}, never its text), connection (non-sqlite only:
    // {host, port, database, schema, password_env, dsn_source, dsn_set}), error (failure only).
    // server_version/schema_version are null when not reachable.
    [[nodiscard]] std::string storage_check_to_json(const StorageCheck& check);
} // namespace kaarne::Orchestrator
