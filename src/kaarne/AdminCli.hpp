// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// The five offline admin subcommands (60% of the old
// main.cpp) moved out here — main() itself is left to do exactly one thing:
// decide whether argv names a subcommand or starts the server. This is also
// where `--backup` and future subcommands land without re-growing
// main.cpp.

#include "kaarne/Orchestrator/PromptMacros.hpp"

#include <cstddef>
#include <expected>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace kaarne::Storage
{
    class Database;
} // namespace kaarne::Storage

namespace kaarne
{
    int run_add_principal(const std::vector<std::string>& args);
    // Remediation for a stray principal a session
    // accidentally minted into the LIVE db during a smoke test
    // (there is no tool-layer way to remove one).
    // Hard-deletes the row (Storage::delete_principal), never a soft
    // revoke; see AdminCli.cpp's own comment for the exact usage/output.
    int run_remove_principal(const std::vector<std::string>& args);
    // `kaarne --list-principals` — a thin CLI wrapper over the pre-existing
    // Storage::list_principals (already used by the dashboard's own
    // GET /api/principals route); added alongside --remove-principal so
    // an operator can confirm a name is really gone without opening the
    // database directly.
    int run_list_principals(const std::vector<std::string>& args);
    int run_add_workspace(const std::vector<std::string>& args);
    int run_set_member(const std::vector<std::string>& args);
    int run_assign_repo(const std::vector<std::string>& args);
    int run_add_repo(const std::vector<std::string>& args);
    // The repo-identity policy
    // only ever SETS local_root once (index()'s own "only when unset"
    // guard, ToolsIndex.cpp); this is the explicit escape hatch for when a
    // project genuinely moves. See AdminCli.cpp's own comment for the
    // stale-content disclosure this prints.
    int run_rebind_repo_root(const std::vector<std::string>& args);
    // `kaarne move-root <old> <new>`:
    // a dry run by default; --apply --expected-count N runs the move_root job
    // (Storage/MoveRoot.hpp) on the JobRunner; --job <id> confirms or
    // resumes one. Exit 0 done / dry run, 1 error, 2 usage, 3 waits for the
    // user's own rename (awaiting_confirmation), 4 interrupted or failed.
    int run_move_root(const std::vector<std::string>& args);
    // `kaarne rename-path <repo> <old> <new>`:
    // a dry run by default; --prepare --expected-count N creates the rename_path
    // job (Storage/RenamePath.hpp), holds the repo and stops (exit 3: rename the
    // folder now); --job <id> --resume applies it. Exit 0 done / dry run, 1
    // error, 2 usage, 3 prepared, 4 interrupted or failed.
    int run_rename_path(const std::vector<std::string>& args);
    // `kaarne rename-symbols <repo>... --name-map Old=New`:
    // a dry run by default (exit 5 = a blocking finding); --measure the exact pairs after the commit, nothing kept;
    // --prepare --expected-count N creates the rename_symbols job (Storage/RenameSymbols.hpp) and holds the repos
    // (exit 3: land the commit now); --job <id> --resume applies it. Exit 0, 1 error, 2 usage, 3 prepared, 4 not done.
    int run_rename_symbols(const std::vector<std::string>& args);
    // `kaarne rename-workspace <old> <new>`:
    // a dry run by default; --apply --expected-count N runs the rename_workspace
    // job (Storage/NameOps.hpp); --folder FROM=TO adds folders that move with it;
    // --job <id> confirms or resumes one. Exit 0 done / dry run, 1 error, 2 usage,
    // 3 waits (awaiting_confirmation), 4 interrupted or failed. (--assign-repo is the
    // dry-run-first front of the move_repo job for a repo in another workspace.)
    int run_rename_workspace(const std::vector<std::string>& args);
    // `kaarne merge-workspace <from> <into>`:
    // a dry run by default; --apply --expected-count N runs the merge_workspace job
    // (Storage/MergeWorkspace.hpp; NOT reversible -- the undo is the job's database copy);
    // --job <id> confirms or resumes one. Exit codes as rename-workspace.
    int run_merge_workspace(const std::vector<std::string>& args);
    // Offline
    // roster provisioning; see AdminCli.cpp's own comment for the full
    // flag set and why this exists alongside the HTTP roster API.
    int run_add_agent_profile(const std::vector<std::string>& args);
    // --add-agent-profile's own
    // twin for an already-provisioned row (e.g. flipping can_delegate on
    // an existing "Overseer" profile); see AdminCli.cpp's own comment.
    int run_edit_agent_profile(const std::vector<std::string>& args);
    // Exit 0 parity / 2 difference / 1 error.
    int run_check_profile_parity(const std::vector<std::string>& args);
    // `kaarne
    // --export-profiles <workspace> <dir>` writes one <name>.json per roster
    // profile plus roster.json (the policies); `kaarne --import-profiles
    // <workspace> <dir> [--skip-existing|--overwrite] [--dry-run]` creates
    // the missing ones. No token, credential or endpoint URL is ever
    // written; an endpoint travels by NAME. See AdminCli.cpp's own comment.
    int run_export_profiles(const std::vector<std::string>& args);
    int run_import_profiles(const std::vector<std::string>& args);
    // `kaarne --import-briefs
    // <workspace> <dir>` writes each <name>@v<N>.md as DB brief revision N
    // with its sha256; idempotent by (name, N, sha256), a different sha256
    // for an existing (name, N) is refused (exit 1, nothing written).
    int run_import_briefs(const std::vector<std::string>& args);

    // The offline macro lint. `kaarne
    // --lint-macros <file|dir> [--scope install|spawn] [--channel system|prompt]`
    // needs no database and no daemon (an empty KAARNE_HOME works): it reads the
    // text, runs PromptMacros::lint_prompt_macros and prints one line per
    // finding. A `.json` file is a profile (its `system_prompt_append` is
    // linted as system-channel role text); any other file is raw text (default
    // channel: prompt; a directory contributes its `.json` and `.md` files,
    // non-recursive). Exit 0 with the warnings printed, 1 when any finding is an
    // error (an unknown name, a macro in the wrong channel/scope, a malformed
    // `{{`) or the path cannot be read, 2 on a usage error.
    // `kaarne doctor` calls lint_macros_path over packaging/briefs,
    // packaging/profiles and the emitted CLAUDE.md template.
    struct MacroLintReport
    {
        std::size_t files = 0;
        std::vector<std::string> errors;   // "<where>:<line>: error: <text>"
        std::vector<std::string> warnings; // "<where>:<line>: warning: <text>"
        [[nodiscard]] bool ok() const { return errors.empty(); }
    };
    // `scope_name`: "spawn" (install|spawn|origin, plus the prompt scope for a
    // prompt-channel text) or "install" (install only). `channel_override`:
    // "system", "prompt" or empty (= by file kind). An unknown name in either is
    // reported as an error in the returned report.
    [[nodiscard]] MacroLintReport lint_macros_path(
        const std::filesystem::path& path, std::string_view scope_name = "spawn", std::string_view channel_override = {});
    int run_lint_macros(const std::vector<std::string>& args);
    int run_set_auto_repair(const std::vector<std::string>& args);
    int run_backup(const std::vector<std::string>& args);

    // The dev-phase wipe: deletes every code-index table (regenerable
    // by re-indexing) and nothing else — memories/plans/tasks/workspaces/
    // principals survive. Requires the literal argument "--confirm".
    int run_reset_code_index(const std::vector<std::string>& args);

    // The operator entry point into
    // Orchestrator::reap_worktrees; see AdminCli.cpp's own comment for
    // the full flag set, the safety posture, and why this is the SAME
    // function the dashboard process's own daily tick calls.
    int run_reap_worktrees(const std::vector<std::string>& args);

    // `kaarne --reap-quick-chat --dry-run|--confirm-delete [--older-than-days N]`:
    // the user's entry point into Orchestrator::sweep_quick_chat_scratch (the
    // per-session scratch dirs under central_quick_chat_root()). A real pass
    // is refused (exit 2) without --confirm-delete; see AdminCli.cpp.
    int run_reap_quick_chat(const std::vector<std::string>& args);
    // `kaarne memory prune --dry-run|--confirm-delete [--retention-days N]`
    // One pass of
    // Storage::prune_superseded_memories against the admin database.
    // --dry-run lists what would be purged and writes nothing;
    // --confirm-delete purges (tombstones). N defaults to
    // memory.superseded_retention_days (0 = keep forever: nothing happens).
    int run_memory(const std::vector<std::string>& args);

    // `kaarne --write-build-presets
    // [--allow-worktree] [<repo-root>]`: writes CMakeUserPresets.json +
    // kaarne-build.bat/.sh into a checkout that never goes through
    // provision_worktree (the primary checkout an operator's own IDE
    // opens, never a worktree) via Orchestrator::write_build_presets_for_
    // checkout — see that function's own comment (Worktree.hpp) for the
    // naming/idempotency contract. No Storage::Database is opened at all
    // (unlike every subcommand above); `<repo-root>` defaults to the same
    // KAARNE_REPO_ROOT/KAARNE_PROJECT_ROOT/CLAUDE_PROJECT_DIR/cwd precedence
    // resolve_database_path's callers already use. Exit 2 (never 1) when
    // the checkout has no detectable build system, OR when the resolved
    // target is a linked worktree and `--allow-worktree` was not given
    // (see write_build_presets_for_
    // checkout's own header comment for that refusal's exact contract) —
    // see AdminCli.cpp's own comment for the exact usage.
    int run_write_build_presets(const std::vector<std::string>& args);

    // `kaarne --write-build-launchers [--check]
    // <worktree>`: re-render an existing Kaarne worktree's kaarne-build.bat/.sh
    // from this binary's template; see AdminCli.cpp for the exit codes.
    int run_write_build_launchers(const std::vector<std::string>& args);

    // `kaarne --set-root
    // <build|cache|worktrees> <path>`: persists one of the three roots
    // (Orchestrator::RootsConfig.hpp) into config.json, so every process
    // on the machine resolves it the same way from then on, not just the
    // shell that had the matching KAARNE_*_ROOT env var exported. No
    // Storage::Database opened — same shape as run_write_build_presets
    // above. See AdminCli.cpp's own comment for the exact usage/output.
    int run_set_root(const std::vector<std::string>& args);

    // `kaarne --show-roots` — prints each of the three roots' resolved
    // value AND its source (env|config|default), so an operator debugging
    // a shell with no env var resolving to a
    // stale default can see what ANY shell on the machine would resolve
    // without having to reason about the precedence by hand.
    //
    // Also prints
    // the build-root disk budget's own two settings (build_budget_bytes,
    // build_reap) and the CURRENT used bytes across build_root() — see
    // AdminCli.cpp's own comment for the exact line format.
    int run_show_roots(const std::vector<std::string>& args);

    // `kaarne --set-build-budget <bytes|NG>`. Parses
    // `<bytes|NG>` (a plain integer, or one with a K/M/G/T suffix, e.g.
    // "40G") via Orchestrator::parse_byte_size and persists the resulting
    // byte count into config.json (Orchestrator::set_build_budget_bytes).
    // No Storage::Database opened — same shape as run_set_root.
    int run_set_build_budget(const std::vector<std::string>& args);

    // `kaarne --set-build-reap auto|manual`. Persists the
    // reap mode into config.json (Orchestrator::set_build_reap_mode).
    // "manual" until the user explicitly flips it to "auto" — automatic
    // deletion is opt-in.
    int run_set_build_reap(const std::vector<std::string>& args);

    // `kaarne --set-max-worktrees <n>`. Parses `<n>` (a plain
    // non-negative integer; "0" means unlimited) via
    // Orchestrator::parse_worktree_cap and persists it into config.json
    // (Orchestrator::set_max_worktrees_per_repo). No Storage::Database
    // opened — same shape as run_set_root/run_set_build_budget.
    int run_set_max_worktrees(const std::vector<std::string>& args);

    // `kaarne --list-build-candidates` — the DRY RUN entry
    // point: opens the admin database (same as --reap-worktrees, purely
    // to fetch the agent_session rows the running-session guard needs —
    // see build_reap_session_records in AdminCli.cpp), runs
    // Orchestrator::census_build_budget against the REAL build_root(),
    // and prints the same table format_build_budget_candidates_table
    // renders — path, kind, size, last-write, both guards, exempt,
    // eligible, reason, plus a summary line with used/budget/over-budget
    // bytes and the resolved reap mode. NEVER deletes anything — purely a
    // read-only census, safe to run against a real, populated
    // build_root().
    int run_list_build_candidates(const std::vector<std::string>& args);

    // `kaarne --tool-call-stats`: AVG(duration_ms)/failure-rate GROUP BY
    // name across the whole `tool_call` table (Storage::ToolCallStore::
    // tool_call_stats), printed as a plain table. Deliberately an OFFLINE
    // admin subcommand — same shape as --backup/--reset-code-index/
    // --list-build-candidates above, a separate process invocation from
    // the daemon — specifically so this aggregate query can never be
    // reached from GET /api/agent-sessions[?workspace=all] or any other
    // polled route sessionStore.js's ~4s poll could hit; see AdminCli.cpp's
    // own comment on this function for the HOTFIX-board precedent this is
    // avoiding.
    int run_tool_call_stats(const std::vector<std::string>& args);

    // `kaarne --set-cache-backend local|s3 [--endpoint <url>] [--bucket
    // <name>] [--region <region>] [--prefix <key-prefix>] [--use-ssl
    // true|false]`. Persists
    // into config.json via Orchestrator::set_cache_backend; NEVER accepts
    // or writes AWS_* credentials (there is no flag for them — see
    // AdminCli.cpp's own comment and RootsConfig.hpp's header comment for
    // where credentials actually come from). No Storage::Database opened
    // — same shape as run_set_root/run_set_max_worktrees.
    int run_set_cache_backend(const std::vector<std::string>& args);

    // `kaarne --set-storage <sqlite|postgres>
    // [--dsn <dsn>] [--schema <name>] [--password-env <ENV_VAR_NAME>] [--pool-readers <N>]`:
    // persists the `storage.*` keys into config.json (Orchestrator::set_storage) and echoes
    // the stored values, tab-separated, one per line -- the dsn redacted, the password only
    // ever as the NAME of its env var. backend=postgres IS written (the install wizard's
    // path); `kaarne storage check` then refuses it as "not available in this build". Exit 0
    // ok; 1 refused (unknown backend by name, a dsn carrying a password, a malformed
    // schema/env-var name, readers out of range -- nothing written); 2 usage error.
    int run_set_storage(const std::vector<std::string>& args);

    // `kaarne storage check [--json]` -- the ONE storage validation entry point (the install
    // wizard and GET /api/storage call the same Orchestrator::run_storage_check). Prints the
    // resolved backend + source and the connection facts; --json prints the stable object
    // (Orchestrator::storage_check_to_json). Exit 0 reachable and writable; 1 not (refused,
    // unknown backend, unreachable); 2 usage error (anything but `check [--json]`).
    //
    // Storage/StorageExport.hpp -- the same entry point copies the configured
    // storage (env > config.json > default) out and in, backend-neutral:
    //   `kaarne storage export <dir|file.jsonl> [--json]`  every table as JSON lines + manifest.json
    //       (the source opened read-only; refuses an existing file / non-empty directory);
    //   `kaarne storage import <dir|file.jsonl> [--replace] [--json]`  into the configured storage,
    //       refusing (exit 1, nothing written) an export whose schema version is not this binary's --
    //       checked before the target is opened -- and a non-empty target unless --replace.
    // Text output: key<TAB>value lines, then `table<TAB><name><TAB><rows>` and
    // `search<TAB><corpus><TAB><documents>` per section; --json prints the manifest. The database is
    // printed as its path (sqlite) or storage_target_for_log (a DSN, never a password).
    int run_storage(const std::vector<std::string>& args);

    // `kaarne --set-census-interval <seconds>`. Persists into config.json via Orchestrator::
    // set_census_interval_seconds; --show-roots' own extension prints the
    // resolved value/source. Same "validate, persist, echo the resolved
    // value" shape as run_set_max_worktrees. The background refresher
    // thread re-resolves this fresh every tick, so a change here takes
    // effect without a daemon restart.
    int run_set_census_interval(const std::vector<std::string>& args);

    // The session-
    // age reaper's two settings (RootsConfig session_reap_enabled /
    // session_reap_after_hours). `--set-session-reap on|off` (default OFF:
    // the daemon never reaps until the user turns it on);
    // `--set-session-reap-hours <H>` (default 24; whole hours
    // >= 24 only -- off is `--set-session-reap off`). Both printed by
    // --show-roots. No Storage::Database opened.
    int run_set_session_reap(const std::vector<std::string>& args);
    int run_set_session_reap_hours(const std::vector<std::string>& args);

    // The build
    // reaper's age floor (`--set-build-reap-hours <H>`, whole hours >= 24,
    // default 24) and the reap thread's run interval (`--set-reap-interval
    // <H>`, 0.25..168 h, default 24). Both validated by the SAME shared
    // validators the admin PUT /api/instance/reap-settings route uses;
    // both printed by --show-roots. No Storage::Database opened.
    int run_set_build_reap_hours(const std::vector<std::string>& args);
    int run_set_reap_interval(const std::vector<std::string>& args);

    // The directory indexer's two admin
    // budgets (RootsConfig index_max_depth / index_walk_budget_entries).
    // `--set-index-max-depth <N>` (default 32, 1..256: the ceiling an
    // explicit index `maxDepth` may not exceed); `--set-index-walk-budget
    // <N>` (default 200000, 1000..10000000: directory entries one walk may
    // visit). Both printed by --show-roots. No Storage::Database opened.
    int run_set_index_max_depth(const std::vector<std::string>& args);
    int run_set_index_walk_budget(const std::vector<std::string>& args);

    // `kaarne --set-test-concurrency <n>` (the queue IS the lock).
    // Parses `<n>` (a plain positive integer -- 0 is rejected, unlike
    // --set-max-worktrees's own "0 means unlimited") via Orchestrator::
    // parse_concurrency and persists it into config.json (Orchestrator::
    // set_test_concurrency). Bounds how many `test` jobs for the SAME
    // repo Orchestrator::BuildJobScheduler lets run at once; --show-roots'
    // own extension prints the resolved value/source. No Storage::
    // Database opened — same shape as run_set_root/run_set_max_worktrees.
    int run_set_test_concurrency(const std::vector<std::string>& args);

    // `kaarne --set-build-concurrency <n>`. Same shape as run_set_test_
    // concurrency, against Orchestrator::set_build_concurrency -- bounds
    // configure|build|all jobs for the SAME repo, independently of
    // test_concurrency.
    int run_set_build_concurrency(const std::vector<std::string>& args);

    // `kaarne gate
    // take|queue`, the manual runner's half of the machine-wide ticket
    // queue (BuildJobRegistry.hpp's GATE-FIFO section). No Storage::Database
    // opened, no daemon contacted -- the ledger is files.
    //   kaarne gate take --owner "<who>" --winpid <pid> [--dir <gate-lock-dir>] [--timeout-sec <s>]
    //     Takes a ticket (held by THIS process: a Ctrl-C/kill drops it),
    //     waits until it is the head AND the lock dir is free, creates the
    //     lock with owner.txt "<who> <utc> pid=<winpid> winpid=<winpid>
    //     via=gate-take", prints that line on stdout, exit 0. `--winpid` is
    //     REQUIRED and must be a live process (the caller's shell:
    //     $(cat /proc/$$/winpid)) -- it keeps the lock live after this
    //     process exits. Timeout (default 540 s) -> ticket dropped,
    //     "LOCK-BUSY <owner.txt>" on stdout, exit 1. Bad usage -> exit 2.
    //     Release with `kaarne gate release` below (a raw `rm -rf <dir>` from
    //     an agent session is denied by the kaarne-guard-kill hook).
    //   kaarne gate queue [--dir <gate-lock-dir>]
    //     Prints the lock owner and every live ticket in machine-wide order.
    //   kaarne gate release --owner "<who>" [--dir <gate-lock-dir>]
    //     Removes the lock ONLY when owner.txt starts with
    //     <who> (then end or whitespace) and is not a daemon job's line
    //     (Orchestrator::release_manual_gate_lock: rename-aside + re-verify).
    //     Released -> "released <dir> (owner: ...)", exit 0; no lock dir ->
    //     "no lock <dir>", exit 0; another owner, a daemon job's lock, no
    //     owner.txt, or a dir that changed underneath -> a message on
    //     stderr, untouched, exit 1. Missing --owner -> exit 2.
    // `--dir` defaults to resolve_gate_lock_dir(); pass it explicitly from a
    // shell that exported a scratch KAARNE_BUILD_ROOT (the subset protocol).
    int run_gate(const std::vector<std::string>& args);

    // The testable core of `--backup` (see AdminCli.cpp's own comment) —
    // a VACUUM INTO snapshot plus a memory-export JSON, against an
    // already-open Database rather than one resolved from the
    // environment, so a restore test can call it directly.
    [[nodiscard]] std::expected<void, std::string> backup_database(
        kaarne::Storage::Database& db, const std::string& backup_dir, std::string_view timestamp);
} // namespace kaarne
