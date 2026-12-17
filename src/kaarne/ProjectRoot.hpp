// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

namespace kaarne
{
    // The last-resort default `resolve_database_path` falls back to —
    // shared here (not left as a Server.cpp-local constant) specifically
    // so main.cpp's CLI paths (e.g. `--add-principal`, which needs a
    // Database directly, without constructing a full Server) can resolve
    // the identical path Server::create would, rather than hand-rolling a
    // second copy of the literal that could drift out of sync.
    //
    // This value means "the default data
    // root's database", not the cwd's (default_data_root_holder below). The
    // ./.kaarne/kaarne.db spelling is used while that is the one in
    // use (HomeMigration.hpp). The same holds for every <root> path below.
    inline constexpr std::string_view kDefaultDatabasePath = "./.kaarne/kaarne.db";

    // THE DATA ROOT.
    // The directory holding the database, and for a default install also
    // server.log, crash.log, config.json and the daemon's control files. A
    // project-local .kaarne is project wiring, never a daemon's data.
    //
    // A KAARNE SOURCE CHECKOUT (the dev marker): `dir` directly holds both
    // CMakeLists.txt and src/kaarne/main.cpp. Both are tracked, so every clone,
    // branch and worktree has them; package-release ships neither, so an
    // installed kaarne never matches. No walk upward.
    [[nodiscard]] bool is_kaarne_source_checkout(const std::filesystem::path& dir);

    // What holds the default data directory when no override is set: `cwd` when
    // it is a source checkout (C:\Projects\app\.kaarne IS the live database, and a
    // bare CLI run from there must keep opening it), else default_home_root()
    // (HomeMigration.hpp), the same place Orchestrator::kaarne_home_dir() is under.
    [[nodiscard]] std::filesystem::path default_data_root_holder(const std::filesystem::path& cwd);
    [[nodiscard]] std::filesystem::path default_data_root_holder();

    // Resolves the path Kaarne's database should live at, checked in order:
    //
    // 1. `kaarne_repo_root` — the SHARED repo root a session was bound
    //    into, distinct from where it's actually working (see
    //    `kaarne_project_root` below). Two-variable split: a single variable was being
    //    asked to mean both "where am I working" and "where's the shared
    //    database" at once, and picking one meaning broke the other's
    //    use. This is the ONLY variable that ever mattered for THIS
    //    function pre-split — kept as the highest-priority check so a
    //    caller that sets it always wins, matching KAARNE_PROJECT_ROOT's
    //    own former precedence.
    // 2. `kaarne_project_root` — Kaarne's own, client-agnostic "what am I
    //    working in" signal. Still checked here, second, purely for
    //    backward compatibility with any `.mcp.json` written before this
    //    split (direct/non-worktree setups via `kaarne-index --init` /
    //    `kaarne setup` never gained a separate KAARNE_REPO_ROOT — their
    //    project_root already IS the repo root, so this fallback
    //    reproduces their exact prior behavior unchanged).
    // 3. `claude_project_dir` — Claude Code's own convenience env var
    //    (`CLAUDE_PROJECT_DIR`). AMBIENT, nobody sets it to choose a database
    //    (an agent session's temporary folder must never hold
    //    one), so it counts only when it names a Kaarne source checkout.
    // 4. `default_relative_path` — the last resort. kDefaultDatabasePath
    //    means the default data root: "./<dir>/<file>" in a source checkout
    //    (byte-unchanged), else <default_home_root()>/<dir>/<file>. Any other
    //    value is returned as given.
    //
    // An empty value counts as unset. Reads the environment only for the
    // profile variable of step 4, and the disk only for the marker and
    // HomeMigration's directory choice.
    //
    // Not MCP-specific — moved out of kaarne::Mcp
    // into this root-level home alongside Env.hpp/Utf8Path.hpp/Net.hpp so
    // kaarne-index (which links kaarne_core only, never kaarne_mcp — a
    // build-enforced "the CLI never grows MCP awareness" guarantee)
    // can resolve the identical database path Server::create and
    // AdminCli.cpp's admin subcommands do, without pulling in MCP.
    [[nodiscard]] std::string resolve_database_path(
        std::optional<std::string> kaarne_repo_root,
        std::optional<std::string> kaarne_project_root,
        std::optional<std::string> claude_project_dir,
        std::string_view default_relative_path);

    // The SAME three-variable precedence
    // resolve_database_path itself already encodes above, factored out as
    // its own pure sibling for a caller that only wants to know "which
    // repo root did THIS process's own database resolve from," not a
    // full database path. ApiRoutes.cpp's quick-chat/no-repo launch
    // fallback already inlines this identical 3-variable
    // chain locally (own_root's own comment there: "propagate THIS
    // server's own resolved repo/project root ... into the spawned
    // session's KAARNE_REPO_ROOT, so it opens the SAME shared database
    // this server is running against instead of an isolated, near-empty
    // one"); Worktree.cpp's provision_worktree (its
    // `daemon_repo_root` parameter) needs the exact same answer for
    // worktree launches, which previously derived a child's KAARNE_REPO_
    // ROOT from Discovery::git_top_level(working_dir) instead — correct
    // by coincidence for a worktree of an already-registered repo (whose
    // git top-level happens to trace back to the process's own anchor),
    // provably wrong for a working_dir Kaarne has never registered (a
    // freshly cloned foreign repo): git_top_level
    // there resolves to the FOREIGN clone's own root, so the spawned
    // child opened a brand-new, empty database inside that clone instead
    // of the real shared one. This function is the ONE shared, testable
    // place that chain now lives, so a third hand-copy never has to be
    // written for the next caller with the same need.
    //
    // Returns std::nullopt (never "") when every input is absent/empty —
    // "no override resolvable" is a distinct, honest outcome from
    // "resolved to an empty string," same convention every Storage-layer
    // optional-string field in this codebase already follows.
    [[nodiscard]] std::optional<std::string> own_repo_root_env(
        std::optional<std::string> kaarne_repo_root,
        std::optional<std::string> kaarne_project_root,
        std::optional<std::string> claude_project_dir);

    // A `kaarne --detach` daemon
    // started with a scratch KAARNE_HOME but an inherited KAARNE_PROJECT_ROOT
    // opened the LIVE database. A PRIVATE home now owns its database.
    // "Private" is LogPath.hpp's explicit_private_kaarne_home():
    // KAARNE_HOME set non-empty and not merely the default home
    // (<USERPROFILE|HOME>/.kaarne) -- the Codex MCP config and the live
    // production daemon carry exactly that default and keep the project-root
    // database.
    //
    // The database path plus where it came from. `source` is one of:
    // "KAARNE_HOME" (a private home: <KAARNE_HOME>/.kaarne/kaarne.db),
    // "repo-root", "project-root", "claude-project-dir", "dev-checkout" (the
    // cwd is a source checkout), "default" (under the user profile).
    struct DatabasePathResolution
    {
        std::string path;
        std::string source;
    };

    // Precedence:
    //   KAARNE_REPO_ROOT (explicit, non-empty) > private KAARNE_HOME
    //   (<private_home>/.kaarne/kaarne.db) > KAARNE_PROJECT_ROOT >
    //   CLAUDE_PROJECT_DIR (source checkout only) > the cwd when it is a source
    //   checkout > the user profile.
    // KAARNE_REPO_ROOT is the explicit "bound into this repo" signal (and what
    // test fixtures isolate each case with); KAARNE_PROJECT_ROOT is the ambient
    // value an agent-session env inherits, which a private home now beats.
    // Residual: an inherited KAARNE_REPO_ROOT still wins -- a scratch daemon
    // clears it. `private_home` unset: exactly
    // resolve_database_path(...) (byte-identical path), labelled with the
    // variable that decided it.
    [[nodiscard]] DatabasePathResolution resolve_database_path_with_source(
        std::optional<std::string> private_home,
        std::optional<std::string> kaarne_repo_root,
        std::optional<std::string> kaarne_project_root,
        std::optional<std::string> claude_project_dir,
        std::string_view default_relative_path);

    // The one environment reader every database opener uses (Server::create,
    // the admin CLI, kaarne-index, doctor, setup, storage check), so a
    // scratch-home CLI and its daemon agree on the database:
    // explicit_private_kaarne_home(), KAARNE_REPO_ROOT, KAARNE_PROJECT_ROOT,
    // CLAUDE_PROJECT_DIR.
    [[nodiscard]] DatabasePathResolution resolve_database_path_from_env(
        std::string_view default_relative_path = kDefaultDatabasePath);

    // The data root this process resolves to, derived from
    // resolve_database_path_from_env so the two can never disagree. `dir` is
    // absolute (the database's directory), `holder` its parent (what a child's
    // KAARNE_REPO_ROOT must name to open the same database), `source` as above.
    struct DataRootResolution
    {
        std::string dir;
        std::string holder;
        std::string source;
    };
    [[nodiscard]] DataRootResolution resolve_data_root_from_env();

    // The value a process spawned by this one (a worktree or quick-chat session,
    // a generated .mcp.json) needs as KAARNE_REPO_ROOT to open THIS process's
    // database. Unlike own_repo_root_env it answers for the default data root too:
    // nothing else would keep the child from opening a database under its own
    // KAARNE_PROJECT_ROOT or git top-level. Otherwise exactly own_repo_root_env, with
    // CLAUDE_PROJECT_DIR under the database's own rule; nullopt for a source-checkout
    // cwd, where the caller's git top-level is the same checkout.
    [[nodiscard]] std::optional<std::string> own_database_root_env();

    // The KAARNE_REPO_ROOT a config generated for a project (`kaarne setup`, `kaarne-index
    // --init`) carries, so a stdio Kaarne started from it opens the database the daemon
    // does and not one under its KAARNE_PROJECT_ROOT: the data root's holder for a default
    // or private-home data root, else "" (write_mcp_json_stdio: leave the key alone).
    [[nodiscard]] std::string generated_config_repo_root();

    // Why `project_root` holds a store of its own --
    // "holds its own database <path>" when <project_root>/.kaarne/kaarne.db exists, else (only
    // when `count_checkout`) "is a kaarne source checkout" -- or "" when it holds none. Doctor
    // passes count_checkout=false: a worktree is a checkout whose sessions open the shared store.
    [[nodiscard]] std::string project_own_store_reason(const std::filesystem::path& project_root, bool count_checkout);

    // True when `a` and `b` name the same directory: filesystem::equivalent when both exist,
    // else their absolute, lexically normal forms (no trailing separator) compare equal.
    [[nodiscard]] bool same_directory(const std::filesystem::path& a, const std::filesystem::path& b);

    // The database a root opens: <root>/.kaarne/kaarne.db, as UTF-8 text.
    [[nodiscard]] std::string database_path_for_root(const std::string& root);

    // generated_config_repo_root for a config written FOR `project_root`
    // (--project-root wins; never bind past a project database). With the "default" data root
    // and a project that holds its own store (own_store non-empty), `value` is "": the
    // config's KAARNE_PROJECT_ROOT opens that store. A default install (no checkout, no
    // project database) keeps the profile folder. A private KAARNE_HOME is returned as is --
    // the caller refuses it when it differs from a project with its own store.
    struct ConfigRepoRoot
    {
        std::string value;     // what to pass write_mcp_json_stdio as repo_root ("" = leave the key alone)
        std::string source;    // the data root's source label (resolve_database_path_with_source)
        std::string own_store; // project_own_store_reason(project_root, true)
    };
    [[nodiscard]] ConfigRepoRoot generated_config_repo_root(const std::filesystem::path& project_root);

    // A warning line when the data root is the default one while the cwd holds a
    // database of its own (a pre-DB-LOCATION-CWD install): that database is no
    // longer opened and is never moved or deleted. nullopt otherwise.
    [[nodiscard]] std::optional<std::string> ignored_cwd_database_warning();
} // namespace kaarne
