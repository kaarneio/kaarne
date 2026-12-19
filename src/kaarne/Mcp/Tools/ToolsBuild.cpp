// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Mcp/Tools/ToolsBuild.hpp"
#include "kaarne/Brand.hpp"
#include "kaarne/HomeMigration.hpp" // project_config_file
#include "kaarne/LogPath.hpp" // The concurrent-phase wait line also goes to server.log

#include "kaarne/BuildProfile/BuildProfile.hpp"
#include "kaarne/BuildProfile/DaemonBanner.hpp"
#include "kaarne/BuildProfile/BuildProfileDetector.hpp"
#include "kaarne/BuildProfile/TestCaseHistory.hpp" // per-case rows at job end + status fields=[cases]
#include "kaarne/Env.hpp"
#include "kaarne/Hash.hpp"
#include "kaarne/Json.hpp"
#include "kaarne/Mcp/TestCaseHistoryJson.hpp" // status fields=["cases"]
#include "kaarne/Mcp/RebasedWebOnly.hpp" // verify_rebased_web_only for attest webJobId
#include "kaarne/Mcp/MergeAdmission.hpp" // classify_web_only + the primary checkout a web attestation is classified against
#include "kaarne/Mcp/ReportGate.hpp"
#include "kaarne/Mcp/RoleBinding.hpp"
#include "kaarne/Mcp/ToolDeps.hpp"
#include "kaarne/Mcp/Tools/ToolHelpers.hpp"
#include "kaarne/Mcp/Tools/ToolsBuildStorage.hpp" // The per-job test storage backend + provenance
#ifndef KAARNE_ENABLE_DEBUG_TOOLS
#error "KAARNE_ENABLE_DEBUG_TOOLS must be defined to 0 or 1 (CMakeLists.txt sets it PUBLIC on kaarne_mcp) -- an undefined value would silently read as OFF"
#endif
#if KAARNE_ENABLE_DEBUG_TOOLS
#include "kaarne/Mcp/Tools/ToolsDebug.hpp" // The calling session's debug override test_storage (debug builds only)
#endif
#include "kaarne/Mcp/Tools/ToolsBuildSchedulerKey.hpp" // The one (class, bucket) function ApiRoutes.cpp also uses
#include "kaarne/Mcp/Tools/ToolsBuildTestScope.hpp" // build action=test scope=quick|touched
#include "kaarne/Mcp/Tools/ToolsBuildAreas.hpp" // Area scope: the area list and its selection
#include "kaarne/Mcp/Tools/WaitInbound.hpp" // shared wait-channel shape + unacked-message guard
#include "kaarne/Orchestrator/AgentSessionRegistry.hpp"
#include "kaarne/Orchestrator/BuildJobRegistry.hpp"
#include "kaarne/Orchestrator/BuildJobScheduler.hpp"
#include "kaarne/Orchestrator/BuildReserve.hpp" // RESERVE -- build action=reserve|renew
#include "kaarne/Orchestrator/DirManifest.hpp" // .kaarne-dir.json in the job temp and job log dirs
#include "kaarne/Orchestrator/FreeSpaceFloor.hpp" // A new build/test job is refused below the free-space floor
#include "kaarne/Orchestrator/ClockSeam.hpp" // summary-linger watchdog + build wait deadline through the test-injectable clock
#include "kaarne/Orchestrator/ProcessSupervisor.hpp"
#include "kaarne/Orchestrator/PolicyGates.hpp" // kRoleCapPrimaryMergeFfGated for the Verifier auto-review
#include "kaarne/Orchestrator/LinkedWorktree.hpp"
#include "kaarne/Orchestrator/HarnessRegistry.hpp" // normalize_harness_key (the build wait's codex check)
#include "kaarne/Orchestrator/RegistryProxyClient.hpp"
#include "kaarne/Orchestrator/RootsConfig.hpp"
#include "kaarne/Orchestrator/Worktree.hpp"
#include "kaarne/Platform/Paths.hpp" // temp_dir_env_names for the test-job scratch temp
#include "kaarne/Platform/PlatformName.hpp"
#include "kaarne/Platform/SystemInfo.hpp" // The machine block's commit headroom
#include "kaarne/Platform/Shell.hpp" // Which generated launcher the script host runs
#include "kaarne/Platform/Time.hpp" // machine_cpu_times
#include "kaarne/Storage/AgentProfileStore.hpp"
#include "kaarne/Storage/AgentSessionStore.hpp"
#include "kaarne/Storage/BuildJobStore.hpp"
#include "kaarne/Storage/ChangeStore.hpp"
#include "kaarne/Storage/GateAttestationStore.hpp"
#include "kaarne/Storage/WakeEventStore.hpp"
#include "kaarne/Storage/InstanceHarnessSettings.hpp" // The test_pg_root instance setting
#include "kaarne/Storage/LockTrace.hpp" // LongPollSlot
#include "kaarne/Storage/PathNormalize.hpp"
#include "kaarne/Storage/ReviewStore.hpp"
#include "kaarne/Storage/SnapshotReader.hpp" // The queue snapshot reads on a reader connection
#include "kaarne/Storage/WorkStore.hpp"
#include "kaarne/Storage/WorkspaceStore.hpp"
#include "kaarne/Platform/ProcessTable.hpp" // query_running_process_image_path
#include "kaarne/Utf8Path.hpp"

#include <nlohmann/json.hpp>


#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <charconv>
#include <cmath>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <map>
#include <mutex>
#include <optional>
#include <regex>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

// Kaarne owns the build: `build`, a
// grouped, action-dispatched tool (configure|build|test|all|status) that
// spawns the CALLING session's own worktree's generated
// kaarne-build.bat/.sh (Worktree.cpp's own launcher — this tool never
// re-derives the recipe) and records the run as a `build_job` row.
//
// WORKING DIR: resolved from the calling session's own
// agent_session.working_dir (own_agent_session_id), exactly as
// orchestrator(launch) inherits it — an agent gets no say over it at all,
// `workingDir` is never even read on that path. Only the bare operator
// (stdio, no owning session) may pass `workingDir` explicitly, and even
// then the primary checkout (KAARNE_PROJECT_ROOT, or a path under it) is
// refused for EVERY caller — no profile-NAME carve-out (never hardcode
// one) — UNLESS the calling session's
// own resolved roster profile (agent_profile.can_build_primary_checkout)
// has that flag true. Checked BY
// FLAG VALUE only, resolved the same way can_delegate/max_delegation_depth
// already are in ToolsOrchestrator.cpp (agent_session.role looked up
// against agent_profile by name). Default false, so today's refusal is
// unchanged unless a human explicitly flips the flag for a specific
// profile. The bare operator has no owning session and therefore no
// profile to resolve — its own refusal stays unconditional regardless.
//
// BACKGROUND JOB: deliberately NOT deps.spawn_background_job — that seam
// (ToolDeps.hpp) is typed for Indexing::DirectoryIndexJob specifically and
// feeds Server's own single FIFO directory worker; routing a build job
// through it would wrongly serialize every build behind whatever index
// job happens to be running, and there is no way to hand it a different
// job shape. Instead, this hands off to its own detached std::jthread,
// following the same DISCIPLINE that seam's real worker already
// follows (Server::tool_deps()'s own comment): the job thread never
// touches dispatch_mutex_ (it isn't running from inside dispatch() in the
// first place — there is nothing to release), and every row write goes
// through write_queue.submit(...).get(), the one thread-safe way to touch
// the database from a thread that isn't the dispatching one.
//
// JOB-THREAD LIFETIME: the job thread
// captures a raw Storage::WriteQueue* that stays valid only as long
// as the owning Server does, but it is not `.detach()`ed — both spawn
// sites (run_build_job_in_background's own callers, below) hand the
// std::jthread to Orchestrator::BuildJobRegistry::track_thread instead,
// and Server::~Server() calls BuildJobRegistry::cancel_all() +
// join_all_threads() BEFORE write_queue_ is torn down (Server.cpp), so no
// job thread can outlive the WriteQueue it holds a raw pointer to. A test
// that returns before its spawned job reached a terminal status would
// otherwise trip a heap-corrupting UAF that crashes a later test case —
// see BuildJobRegistry.hpp's own header comment for the full mechanism.
namespace kaarne::Mcp::Tools
{
    namespace
    {
        // The stalled-job test seams (ToolsBuild.hpp).
        struct StallSeams
        {
            std::mutex mutex;
            std::function<void(const std::string&)> post_attestation_hook;
            std::atomic<long long> cancel_settle_ms{0};
            std::atomic<long long> stalled_lock_ms{0};
        };
        StallSeams& stall_seams()
        {
            static StallSeams seams;
            return seams;
        }
        void run_post_attestation_hook(const std::string& job_id)
        {
            std::function<void(const std::string&)> hook;
            {
                std::lock_guard<std::mutex> lock(stall_seams().mutex);
                hook = stall_seams().post_attestation_hook;
            }
            if (hook)
            {
                hook(job_id);
            }
        }

        // A build_job row's summary carries RAW output
        // lines (`tail`, failure excerpts) that may hold invalid UTF-8 (a
        // cp1252 byte in a test name). nlohmann::json::dump() throws on that
        // (type_error 316), which used to abort a job thread right before its
        // finishing write and leave the row running with the gate lock held.
        // Every finishing write dumps through this: invalid bytes -> U+FFFD.
        [[nodiscard]] std::string row_summary_dump(const nlohmann::json& summary)
        {
            return summary.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
        }

        // The per-repo scheduler slot is a COUNTER: a
        // second release would free another job's slot. On a job thread
        // (run_build_job_in_background) the first release wins and any later
        // one (the exception path below) is a no-op; every other thread
        // releases exactly as before.
        thread_local bool t_in_job_thread = false;
        thread_local bool t_job_slot_released = false;
        void release_job_slot(Orchestrator::BuildJobClass job_class, const std::string& scheduler_key)
        {
            if (t_in_job_thread)
            {
                if (t_job_slot_released)
                {
                    return;
                }
                t_job_slot_released = true;
            }
            Orchestrator::BuildJobScheduler::instance().release_slot(job_class, scheduler_key);
        }

        constexpr int kBuildWaitMaxSeconds = 1500;
        // action="wait"'s own default
        // `timeoutSec` when the caller omits it: the recipe value
        // ("build action=wait ... until=terminal
        // timeoutSec=900 in a loop"). The cap stays kBuildWaitMaxSeconds,
        // the SAME ceiling every other `wait` on this tool already has.
        constexpr int kBuildWaitActionDefaultSeconds = 900;
        constexpr std::size_t kBuildLogTailLines = 40;
        constexpr std::size_t kBuildLogsKeepPerWorktree = 20;

        // ------------------------------------------------------------------
        // Small, file-local helpers (same "not worth a shared header"
        // convention every Storage/*.cpp in this codebase already follows
        // for its own five-line duplicates).
        // ------------------------------------------------------------------

        [[nodiscard]] std::string lowercase_ascii(std::string_view text)
        {
            std::string out(text);
            std::transform(out.begin(), out.end(), out.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            return out;
        }

        // Equal-or-under, case-insensitive (Windows path spelling) —
        // `candidate_normalized`/`root_normalized` are both already
        // Storage::normalize_path'd (forward slashes, uppercase drive
        // letter) by the caller; this only adds the full-string lowercase
        // compare normalize_path itself deliberately stops short of (its
        // own header comment: "case-insensitive on Windows drive-letter
        // spelling... beyond that, the caller's spelling discipline...").
        // The fold is the OS's own case rule
        // (Platform::path_key -- the same ASCII fold on Windows, none on
        // POSIX, where /x/Repo and /x/repo are two different checkouts).
        [[nodiscard]] bool path_equal_or_under(const std::string& candidate_normalized, const std::string& root_normalized)
        {
            std::string candidate = Platform::path_key(candidate_normalized);
            std::string root = Platform::path_key(root_normalized);
            while (!root.empty() && root.back() == '/')
            {
                root.pop_back();
            }
            while (!candidate.empty() && candidate.back() == '/')
            {
                candidate.pop_back();
            }
            if (candidate == root)
            {
                return true;
            }
            return candidate.size() > root.size() + 1 && candidate.compare(0, root.size(), root) == 0 && candidate[root.size()] == '/';
        }

        // This file's child processes are
        // Platform::CommandSpec argvs, built by build_job_launcher_command /
        // build_job_rerun_command (ToolsBuild.hpp, defined at the bottom of
        // this file). The hand-written quote_arg the launcher lines used
        // (wrap when empty or holding space/tab/quote, \" for a quote,
        // backslashes never doubled) lives on as
        // WindowsQuoting::escape_quotes, so every Windows command line stays
        // byte-identical (tests/command_spec_test.cpp).

        // A safe, boring directory-name component — keeps only
        // alphanumerics/dash/underscore/dot, replaces everything else with
        // '-', trims leading/trailing '-'/'.'. Deliberately a fresh, small
        // reimplementation rather than reaching into Worktree.cpp's own
        // sanitize_identifier/central_build_dir_candidate (both file-local,
        // anonymous-namespace helpers, out of this task's file scope) —
        // the LOG naming scheme this feeds
        // (build_root()/jobs/<repo-slug>/<branch-slug>/) is a fresh
        // sibling scheme, not required to derive byte-identical slugs to
        // the worktree build-dir naming, only to be stable and collision-
        // unlikely for one given working_dir.
        [[nodiscard]] std::string sanitize_path_component(std::string_view raw)
        {
            std::string out;
            out.reserve(raw.size());
            for (char c : raw)
            {
                if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.')
                {
                    out += c;
                }
                else
                {
                    out += '-';
                }
            }
            while (!out.empty() && (out.front() == '-' || out.front() == '.'))
            {
                out.erase(out.begin());
            }
            while (!out.empty() && (out.back() == '-' || out.back() == '.'))
            {
                out.pop_back();
            }
            return out;
        }

        [[nodiscard]] std::filesystem::path build_job_log_dir(const std::filesystem::path& working_dir)
        {
            std::string repo_slug = sanitize_path_component(kaarne::utf8_string(working_dir.parent_path().filename()));
            if (repo_slug.empty())
            {
                repo_slug = "repo";
            }
            std::string branch_slug = sanitize_path_component(kaarne::utf8_string(working_dir.filename()));
            if (branch_slug.empty())
            {
                branch_slug = "worktree";
            }
            // A SIBLING of build_root()/<repo-slug>/ (the worktree build
            // dirs themselves), same "cargo-target-<repo>" precedent
            // (Worktree.cpp) for why: neither the stray sweep nor
            // the LRU reap enumerates build_root()'s own immediate
            // children looking for anything named "jobs" as a build dir to
            // reclaim.
            return Orchestrator::build_root() / "jobs" / repo_slug / branch_slug;
        }

        [[nodiscard]] bool is_terminal_build_status(std::string_view status)
        {
            // 'orphaned-alive'
            // is treated as terminal HERE even though
            // the underlying process is genuinely still running -- no
            // reader thread in this kaarned lifetime will ever move it
            // further, so a caller's own `wait` must stop expecting one,
            // not busy-poll until its own deadline.
            return status == "succeeded" || status == "failed" || status == "cancelled" || status == "orphaned" ||
                   status == "orphaned-alive";
        }

        // The
        // two seams every scheduler call site (handle_build_run_action,
        // cancel_build_job, build_job_row_json's own queuePosition,
        // reconcile_queued_build_jobs_at_startup) shares, so a job's
        // (class, repo-key) is computed identically no matter which of
        // those call sites is asking. See BuildJobScheduler.hpp's own
        // header comment for why "all" is Build, never a third class.
        using SchedulerKey::job_class_for_action; // defined once in ToolsBuildSchedulerKey.cpp

        // Each class's own capacity (env > config.json > default), resolved
        // fresh at every scheduling decision, never cached.
        [[nodiscard]] int capacity_for_job_class(Orchestrator::BuildJobClass job_class)
        {
            switch (job_class)
            {
            case Orchestrator::BuildJobClass::Test:
                return Orchestrator::resolve_test_concurrency().value;
            case Orchestrator::BuildJobClass::Web:
                return Orchestrator::resolve_web_test_concurrency().value;
            case Orchestrator::BuildJobClass::Build:
                break;
            }
            return Orchestrator::resolve_build_concurrency().value;
        }

        // "the queue IS the lock" is per-REPO -- repo_id is
        // the natural key when this job's own caller has one (an agent
        // session's own agent_session.repo_id, copied onto BuildCallerContext/
        // the build_job row at spawn time). A bare operator with no repo
        // row at all (or a session whose repo_id was never set) falls
        // back to the normalized working_dir instead -- Storage::
        // normalize_path is this codebase's own case-insensitive-on-
        // Windows-drive-letter path key, the SAME one path_equal_or_under
        // above already uses -- so repeat calls against the SAME checkout
        // still queue together, and calls against genuinely different
        // checkouts never contend with each other. The "r:"/"w:" prefixes
        // keep the two namespaces from ever colliding (a repo_id of 7 and
        // a working_dir that happens to normalize to "7" are otherwise
        // indistinguishable strings).
        //
        // NOTE ON repo_id: every build_job row
        // is created with the calling session's agent_session.repo_id, and that
        // column is never populated for a worktree session, so in practice
        // repo_id is NULL on every row and the test/build buckets are "w:<dir>"
        // -- i.e. PER WORKTREE, not per repo (machine-wide serialisation is the
        // gate lock's and the slot dirs' job). Deliberately NOT "fixed" here:
        // filling repo_id would fold every worktree of the repo into one
        // test/build bucket. The web class does not use this key at all (see
        // kWebSchedulerKey).
        // (the function itself is SchedulerKey::repo_or_worktree_key, shared with ApiRoutes.cpp)

        // `build action=webtest
        // scope="browser"`. No schema change: the scope (and the clamped
        // `repeat`, when one was given) is recorded on the row's own
        // targets_json as ["scope=browser", "repeat=N"] -- a plain `webtest`
        // refuses user `targets`, so these two strings can never be anything
        // else -- and every reader below (the scheduler key, the queue reason,
        // the restart re-enqueue) derives the scope from the row the same way.
        constexpr std::string_view kWebScopeBrowserTarget = SchedulerKey::kWebScopeBrowserTarget;
        constexpr std::string_view kWebRepeatTargetPrefix = "repeat=";
        // `all=true` on scope=browser is the row string "all=1" and the child env
        // KAARNE_BROWSER_ALL=1 -- web/tools/browserTouched.mjs then runs every scenario instead of the touched ones.
        constexpr std::string_view kWebAllTarget = "all=1";

        // A plain (non-browser) webtest may run ONE test file and/or a name
        // pattern instead of the profile's whole suite. Both are validated before the row exists and recorded on
        // it as "file=<repo-relative path>" / "pattern=<text>" (no schema change, like repeat / all).
        constexpr std::string_view kWebFileTargetPrefix = "file=";
        constexpr std::string_view kWebPatternTargetPrefix = "pattern=";

        struct WebTestScope
        {
            bool browser = false;
            std::optional<int> repeat; // the clamped value exported as REPEAT; nullopt = not exported
            bool all = false;          // KAARNE_BROWSER_ALL=1: run the whole browser set, not just the touched files
            std::string file;          // plain scope only: the one test file (repo-relative, '/'), "" = the profile's suite
            std::string pattern;       // plain scope only: node --test-name-pattern, "" = none

            // A partial run proves nothing about the whole suite: never an attestation.
            [[nodiscard]] bool partial() const { return !file.empty() || !pattern.empty(); }
        };

        [[nodiscard]] WebTestScope web_test_scope_from_targets(std::string_view action, const std::vector<std::string>& targets)
        {
            WebTestScope scope;
            if (action != "webtest")
            {
                return scope;
            }
            for (const auto& target : targets)
            {
                if (target == kWebScopeBrowserTarget)
                {
                    scope.browser = true;
                }
                else if (target == kWebAllTarget)
                {
                    scope.all = true;
                }
                else if (target.starts_with(kWebRepeatTargetPrefix))
                {
                    const std::string digits = target.substr(kWebRepeatTargetPrefix.size());
                    if (!digits.empty() && digits.size() <= 6 && std::all_of(digits.begin(), digits.end(), [](char c) { return c >= '0' && c <= '9'; }))
                    {
                        scope.repeat = std::stoi(digits);
                    }
                }
                else if (target.starts_with(kWebFileTargetPrefix))
                {
                    scope.file = target.substr(kWebFileTargetPrefix.size());
                }
                else if (target.starts_with(kWebPatternTargetPrefix))
                {
                    scope.pattern = target.substr(kWebPatternTargetPrefix.size());
                }
            }
            if (!scope.browser)
            {
                scope.repeat.reset();
                scope.all = false;
            }
            else
            {
                scope.file.clear();
                scope.pattern.clear();
            }
            return scope;
        }

        [[nodiscard]] WebTestScope web_test_scope_of_row(const Storage::BuildJobRow& row)
        {
            if (row.action != "webtest" || row.targets_json.empty())
            {
                return {};
            }
            std::vector<std::string> targets;
            const auto parsed = nlohmann::json::parse(row.targets_json, /*cb=*/nullptr, /*allow_exceptions=*/false);
            if (parsed.is_array())
            {
                for (const auto& target : parsed)
                {
                    if (target.is_string())
                    {
                        targets.push_back(target.get<std::string>());
                    }
                }
            }
            return web_test_scope_from_targets(row.action, targets);
        }

        // One headless browser at a time per repo: the browser scope is class
        // Web but its own bucket ("<repo key>|browser") with capacity 1, so it
        // never holds (nor waits for) a slot a plain webtest job needs.
        //
        // A scoped test job (scope=
        // quick|touched) never waits behind (nor holds up) the repo's full
        // `test` jobs: its own bucket, keyed by its WORKTREE ("w:<dir>|scoped",
        // capacity 1 -- one self-check per worktree at a time). Machine-wide it
        // is bounded by the concurrent-phase slots it takes like any reader.
        //
        // A `webtest` job's bucket is the CONSTANT SchedulerKey::kWebSchedulerKey
        // (one machine-wide web cap, resolve_web_test_concurrency(), shared by
        // every worktree of this daemon; the file slots in web_slot_dir() extend
        // it across daemons and the gate's own web phases). Its browser scope is
        // the constant "|browser" bucket on top: one headless browser at a time,
        // machine-wide.
        [[nodiscard]] std::string scheduler_key_for_job(const std::optional<std::int64_t>& repo_id, const std::string& working_dir,
            const WebTestScope& web_scope, TestScope::Kind test_scope = TestScope::Kind::Full, std::string_view action = {})
        {
            // One key function; ApiRoutes.cpp's queuePosition reader calls the same one.
            return SchedulerKey::key_for_job(repo_id, working_dir, action, test_scope != TestScope::Kind::Full, web_scope.browser);
        }

        [[nodiscard]] TestScope::Kind test_scope_of_row(const Storage::BuildJobRow& row)
        {
            return row.attempt_of.empty() ? TestScope::kind_from_targets_json(row.action, row.targets_json) : TestScope::Kind::Full;
        }

        [[nodiscard]] std::string scheduler_key_for_row(const Storage::BuildJobRow& row)
        {
            return scheduler_key_for_job(row.repo_id, row.working_dir, web_test_scope_of_row(row), test_scope_of_row(row), row.action);
        }

        [[nodiscard]] int capacity_for_job(
            Orchestrator::BuildJobClass job_class, const WebTestScope& web_scope, TestScope::Kind test_scope = TestScope::Kind::Full)
        {
            return (web_scope.browser || test_scope != TestScope::Kind::Full) ? 1 : capacity_for_job_class(job_class);
        }

        // Whether a stored row is a machine-wide GATE
        // job (ticket, gate position, lock): a top-level test|all, but never a
        // scoped test job (scope=quick|touched takes no ticket; its one
        // exclusive step, when it has one, queues from inside its own run).
        [[nodiscard]] bool row_takes_gate_lock(const Storage::BuildJobRow& row)
        {
            return build_job_takes_gate_lock(row.action, row.attempt_of) && test_scope_of_row(row) == TestScope::Kind::Full;
        }

        // Advisory: the `attestation` a browser job's summary carries.
        constexpr std::string_view kBrowserAttestationNotApplicable =
            "not applicable: scope=browser is advisory -- it records a verdict, never a gate attestation";

        // A browser job's screenshots: `<log dir>/<jobId>-screenshots`, beside
        // `<log dir>/<jobId>.log` (exported to the command as KAARNE_SHOT_DIR,
        // pruned together with the log).
        [[nodiscard]] std::filesystem::path browser_screenshot_dir_for_log(const std::filesystem::path& log_path)
        {
            return log_path.parent_path() / kaarne::path_from_utf8(kaarne::utf8_string(log_path.stem()) + "-screenshots");
        }

        // `status`'s existing top-level `machine.etaSec`
        // is sourced purely from the LIVE process tracker/gate-
        // lock state ("is something running right now?"), never from
        // Storage::median_build_job_duration_sec's own build_job HISTORY.
        // These two are the missing per-job piece, used only by
        // build_machine_status_json's own `queued[].etaSec` below.

        // How many of the most recent completed build_job rows (one exact
        // action+repo_id pair) feed Storage::median_build_job_duration_sec
        // -- small enough that its own full sort is never measurable.
        constexpr int kBuildJobEtaHistoryLimit = 20;

        // The estimate used for an action+repo_id pair with NO completed
        // history yet (a brand-new repo, or an action never run to
        // completion before). Arbitrary and deliberately conservative --
        // there is no real signal to ground it in yet -- but a fallback
        // NUMBER still tells a waiting agent "expect a real wait", unlike
        // 0 (which would read as "no wait at all", the opposite of the
        // truth for a job actually stuck behind a running/queued one).
        constexpr double kBuildJobEtaFallbackSec = 180.0;

        // The exact-match key median_build_job_duration_sec's own two
        // parameters collapse to -- repo_id nullopt vs a real id are
        // deliberately never merged (a bare-operator run with no repo_id
        // is its own history bucket), mirroring that function's own
        // header comment.
        [[nodiscard]] std::string eta_history_key(std::string_view action, const std::optional<std::int64_t>& repo_id)
        {
            return std::string(action) + "|" + (repo_id.has_value() ? std::to_string(*repo_id) : std::string("-"));
        }

        // build_machine_status_json's own one-round-trip snapshot: the
        // queued and running rows it already needed anyway, plus a
        // pre-computed action+repo_id -> seconds estimate map (median
        // history, or kBuildJobEtaFallbackSec when that pair has none
        // yet) for every DISTINCT pair either list actually contains --
        // computed once, inside the SAME write_queue.submit callback that
        // reads the two row lists, rather than one extra round trip per
        // distinct pair.
        struct QueueEtaSnapshot
        {
            std::vector<Storage::BuildJobRow> queued;
            std::vector<Storage::BuildJobRow> running;
            std::unordered_map<std::string, double> estimate_sec;
            // median exclusive-phase duration (see its fill).
            std::optional<double> exclusive_phase_sec;
            // The same recent rows, kept for the per-case
            // phase ETA of a running test job (machine.etaSec).
            std::vector<Storage::BuildJobRow> recent_jobs;
        };

        // The queue snapshot's ONE read (see QueueEtaSnapshot): both row lists,
        // one median per distinct action+repo_id pair and the recent phased
        // rows. Read-only and registry-free, so it runs on a reader connection
        // (build_machine_status_parts' own call site) or as a write-queue job.
        [[nodiscard]] std::expected<QueueEtaSnapshot, Error> read_queue_eta_snapshot_on(Storage::Database& db)
        {
            auto queued_rows = Storage::list_queued_build_jobs(db);
            if (!queued_rows)
            {
                return std::unexpected(queued_rows.error());
            }
            auto running_rows = Storage::list_running_build_jobs(db);
            if (!running_rows)
            {
                return std::unexpected(running_rows.error());
            }
            QueueEtaSnapshot out;
            out.queued = std::move(*queued_rows);
            out.running = std::move(*running_rows);

            std::unordered_map<std::string, std::pair<std::string, std::optional<std::int64_t>>> distinct;
            for (const auto& row : out.queued)
            {
                distinct.emplace(eta_history_key(row.action, row.repo_id), std::pair{row.action, row.repo_id});
            }
            for (const auto& row : out.running)
            {
                distinct.emplace(eta_history_key(row.action, row.repo_id), std::pair{row.action, row.repo_id});
            }
            for (const auto& [key, action_repo] : distinct)
            {
                auto median =
                    Storage::median_build_job_duration_sec(db, action_repo.first, action_repo.second, kBuildJobEtaHistoryLimit);
                if (!median)
                {
                    return std::unexpected(median.error());
                }
                out.estimate_sec[key] = median->has_value() ? **median : kBuildJobEtaFallbackSec;
            }
            // How long an EXCLUSIVE phase holds the
            // lock: the median of recent phased rows' own
            // summary.phases[exclusive].durationSec (a lock waiter
            // behind a phased job waits for that, never for its
            // whole suite). A pure read + JSON parse; nothing here
            // touches AgentSessionRegistry.
            if (auto recent = Storage::list_build_jobs(db, std::nullopt, std::nullopt, 60); recent)
            {
                std::vector<double> durations;
                for (const auto& row : *recent)
                {
                    if (row.action != "test" || row.summary_json.find("\"phases\"") == std::string::npos)
                    {
                        continue;
                    }
                    const auto summary = nlohmann::json::parse(row.summary_json, nullptr, /*allow_exceptions=*/false);
                    if (!summary.is_object() || !summary.contains("phases") || !summary["phases"].is_array())
                    {
                        continue;
                    }
                    for (const auto& phase : summary["phases"])
                    {
                        if (phase.is_object() && phase.value("name", "") == "exclusive" && phase.value("status", "") != "skipped" &&
                            phase.contains("durationSec") && phase["durationSec"].is_number())
                        {
                            durations.push_back(phase["durationSec"].get<double>());
                        }
                    }
                }
                if (!durations.empty())
                {
                    std::sort(durations.begin(), durations.end());
                    out.exclusive_phase_sec = durations[durations.size() / 2];
                }
                out.recent_jobs = std::move(*recent);
            }
            return out;
        }

        // Splits `chunk` on '\n' (stripping a trailing '\r'), appending
        // completed lines to `tail` (capped at kBuildLogTailLines, oldest
        // dropped first) and carrying any trailing partial line forward in
        // `pending` for the next call — the same incremental-line
        // reassembly discipline AgentProcess::read_output's own header
        // comment documents every consumer of it already needs (a line
        // may legitimately split across two reads).
        void append_output_to_tail(std::deque<std::string>& tail, std::string& pending, const std::string& chunk)
        {
            pending += chunk;
            std::size_t newline_pos;
            while ((newline_pos = pending.find('\n')) != std::string::npos)
            {
                std::string line = pending.substr(0, newline_pos);
                if (!line.empty() && line.back() == '\r')
                {
                    line.pop_back();
                }
                tail.push_back(std::move(line));
                if (tail.size() > kBuildLogTailLines)
                {
                    tail.pop_front();
                }
                pending.erase(0, newline_pos + 1);
            }
        }

        // ------------------------------------------------------------------
        // LIVE OUTPUT
        // helpers. A job log is whatever bytes the child printed (a Windows
        // console child may well print code-page bytes that are not UTF-8),
        // and nlohmann::json::dump() THROWS on invalid UTF-8 by default --
        // so every byte that leaves this file as JSON text goes through
        // sanitize_utf8_lossy first (invalid byte -> U+FFFD).
        // ------------------------------------------------------------------

        // Length (1..4) of the well-formed UTF-8 sequence starting at `p`
        // (RFC 3629 table: no overlongs, no surrogates, <= U+10FFFF), or 0
        // when it is invalid or runs past `remaining`.
        [[nodiscard]] std::size_t utf8_valid_sequence_length(const unsigned char* p, std::size_t remaining)
        {
            const unsigned char c = p[0];
            if (c < 0x80)
            {
                return 1;
            }
            std::size_t len = 0;
            unsigned char lo = 0x80;
            unsigned char hi = 0xBF;
            if (c >= 0xC2 && c <= 0xDF)
            {
                len = 2;
            }
            else if (c == 0xE0)
            {
                len = 3;
                lo = 0xA0;
            }
            else if ((c >= 0xE1 && c <= 0xEC) || c == 0xEE || c == 0xEF)
            {
                len = 3;
            }
            else if (c == 0xED)
            {
                len = 3;
                hi = 0x9F;
            }
            else if (c == 0xF0)
            {
                len = 4;
                lo = 0x90;
            }
            else if (c >= 0xF1 && c <= 0xF3)
            {
                len = 4;
            }
            else if (c == 0xF4)
            {
                len = 4;
                hi = 0x8F;
            }
            else
            {
                return 0;
            }
            if (remaining < len || p[1] < lo || p[1] > hi)
            {
                return 0;
            }
            for (std::size_t i = 2; i < len; ++i)
            {
                if (p[i] < 0x80 || p[i] > 0xBF)
                {
                    return 0;
                }
            }
            return len;
        }

        [[nodiscard]] std::string sanitize_utf8_lossy(std::string_view in)
        {
            std::string out;
            out.reserve(in.size());
            const auto* bytes = reinterpret_cast<const unsigned char*>(in.data());
            std::size_t i = 0;
            while (i < in.size())
            {
                const std::size_t len = utf8_valid_sequence_length(bytes + i, in.size() - i);
                if (len == 0)
                {
                    out += "\xEF\xBF\xBD"; // U+FFFD
                    ++i;
                }
                else
                {
                    out.append(in.data() + i, len);
                    i += len;
                }
            }
            return out;
        }

        // How many bytes at the END of `data` are the start of a UTF-8
        // sequence whose remaining bytes have not been written yet (0..3) --
        // what read_build_log_range holds back for the next poll.
        [[nodiscard]] std::size_t utf8_incomplete_suffix_length(std::string_view data)
        {
            for (std::size_t k = 1; k <= 3 && k <= data.size(); ++k)
            {
                const auto c = static_cast<unsigned char>(data[data.size() - k]);
                if ((c & 0xC0) == 0x80)
                {
                    continue; // a continuation byte -- keep looking for its lead
                }
                const std::size_t need = (c >= 0xF0 && c <= 0xF4) ? 4 : (c >= 0xE0 && c <= 0xEF) ? 3 : (c >= 0xC2 && c <= 0xDF) ? 2 : 1;
                return need > k ? k : 0;
            }
            return 0;
        }

        // `line` (already valid UTF-8) cut to at most `max_bytes` on a
        // character boundary, with "…" appended when anything was cut.
        [[nodiscard]] std::string cap_log_line(std::string line, std::size_t max_bytes)
        {
            if (line.size() <= max_bytes)
            {
                return line;
            }
            std::size_t cut = max_bytes;
            while (cut > 0 && (static_cast<unsigned char>(line[cut]) & 0xC0) == 0x80)
            {
                --cut;
            }
            line.resize(cut);
            line += "\xE2\x80\xA6"; // U+2026 HORIZONTAL ELLIPSIS
            return line;
        }

        // Splits `text` into lines ('\n', a trailing '\r' stripped; a final
        // unterminated piece counts as a line, a trailing newline does not
        // add an empty one), keeps the LAST `max_lines`, sanitizes and caps
        // each, then drops the oldest until the total fits `max_total_bytes`.
        // Sets `truncated` when anything older was dropped.
        [[nodiscard]] std::vector<std::string> split_and_cap_log_lines(
            const std::string& text, std::size_t max_lines, std::size_t max_line_bytes, std::size_t max_total_bytes, bool& truncated)
        {
            std::vector<std::string> pieces;
            std::size_t start = 0;
            while (start < text.size())
            {
                auto newline = text.find('\n', start);
                const bool terminated = newline != std::string::npos;
                if (!terminated)
                {
                    newline = text.size();
                }
                std::string line = text.substr(start, newline - start);
                if (!line.empty() && line.back() == '\r')
                {
                    line.pop_back();
                }
                pieces.push_back(std::move(line));
                start = newline + 1;
            }
            if (max_lines == 0)
            {
                truncated = truncated || !pieces.empty();
                return {};
            }
            if (pieces.size() > max_lines)
            {
                truncated = true;
                pieces.erase(pieces.begin(), pieces.begin() + static_cast<std::ptrdiff_t>(pieces.size() - max_lines));
            }
            std::size_t total = 0;
            for (auto& piece : pieces)
            {
                piece = cap_log_line(sanitize_utf8_lossy(piece), max_line_bytes);
                total += piece.size();
            }
            std::size_t drop = 0;
            while (total > max_total_bytes && drop + 1 < pieces.size())
            {
                total -= pieces[drop].size();
                ++drop;
            }
            if (drop > 0)
            {
                truncated = true;
                pieces.erase(pieces.begin(), pieces.begin() + static_cast<std::ptrdiff_t>(drop));
            }
            if (!pieces.empty() && pieces.front().size() > max_total_bytes)
            {
                pieces.front() = cap_log_line(std::move(pieces.front()), max_total_bytes);
            }
            return pieces;
        }

        // Best-effort: keeps at most kBuildLogsKeepPerWorktree *.log files
        // in `dir`, oldest (by last_write_time) removed first. A failure
        // anywhere here (a locked file, a racing concurrent job) is
        // silently tolerated — this is disk-space hygiene, never a reason
        // to fail an already-finished build job.
        void prune_old_build_logs(const std::filesystem::path& dir)
        {
            std::error_code exists_ec;
            if (!std::filesystem::exists(dir, exists_ec) || exists_ec)
            {
                return;
            }
            std::vector<std::filesystem::path> logs;
            std::error_code iter_ec;
            for (auto it = std::filesystem::directory_iterator(dir, iter_ec); !iter_ec && it != std::filesystem::directory_iterator();
                 it.increment(iter_ec))
            {
                std::error_code file_ec;
                if (it->is_regular_file(file_ec) && !file_ec && it->path().extension() == ".log")
                {
                    logs.push_back(it->path());
                }
            }
            if (logs.size() <= kBuildLogsKeepPerWorktree)
            {
                return;
            }
            std::sort(logs.begin(), logs.end(), [](const std::filesystem::path& a, const std::filesystem::path& b) {
                std::error_code ea;
                std::error_code eb;
                return std::filesystem::last_write_time(a, ea) < std::filesystem::last_write_time(b, eb);
            });
            const std::size_t to_remove = logs.size() - kBuildLogsKeepPerWorktree;
            for (std::size_t i = 0; i < to_remove; ++i)
            {
                std::error_code remove_ec;
                std::filesystem::remove(logs[i], remove_ec);
                // A browser job's screenshots go with its log.
                std::error_code shots_ec;
                std::filesystem::remove_all(browser_screenshot_dir_for_log(logs[i]), shots_ec);
            }
        }

        // The READ side
        // of the machine-wide ticket ledger (BuildJobRegistry.hpp): every
        // live ticket, sorted, WITHOUT pruning (a status read never changes
        // disk; waiters prune on their own ticks) -- a ticket whose holder is
        // confirmed dead is just left out.
        [[nodiscard]] std::vector<Orchestrator::GateTicket> read_live_gate_tickets()
        {
            auto tickets = Orchestrator::list_gate_tickets(Orchestrator::gate_ticket_dir(Orchestrator::resolve_gate_lock_dir().value), /*prune=*/false);
            std::erase_if(tickets, [](const Orchestrator::GateTicket& ticket) {
                return ticket.pid.has_value() &&
                    Orchestrator::gate_ticket_holder_state(*ticket.pid, ticket.start_time) == Orchestrator::GateTicketHolder::Dead;
            });
            return tickets;
        }

        // A READER's ticket: a full gate's concurrent phase
        // (phase=concurrent) or a scoped quick step (phase=quick) waiting for
        // a concurrent-phase slot, never for the lock. Every other ticket
        // (phase=exclusive, a whole-suite waiter, a manual taker) is a writer.
        [[nodiscard]] bool is_reader_gate_ticket(const Orchestrator::GateTicket& ticket)
        {
            return ticket.phase == "concurrent" || ticket.phase == "quick";
        }

        // The index of `job_id`'s own daemon ticket in `tickets`, or -1.
        [[nodiscard]] int find_job_gate_ticket(const std::vector<Orchestrator::GateTicket>& tickets, const std::string& job_id)
        {
            for (std::size_t i = 0; i < tickets.size(); ++i)
            {
                if (tickets[i].daemon && tickets[i].job_id == job_id)
                {
                    return static_cast<int>(i);
                }
            }
            return -1;
        }

        // The MACHINE-WIDE gate position of a queued top-level test|all row
        // (1 = head, "you are next"), or 0 for every other row. A ticketed
        // row is its ticket's rank; a row not ticketed yet (still waiting for
        // its own process's scheduler slot) ranks by its queued_at -- the
        // key it WILL register with -- behind the same-process rows ahead of
        // it in that scheduler FIFO (older, not ticketed yet either).
        [[nodiscard]] int machine_gate_position(
            const Storage::BuildJobRow& row, int slot_position, const std::vector<Orchestrator::GateTicket>& tickets)
        {
            if (row.status != "queued" || !row_takes_gate_lock(row))
            {
                return 0;
            }
            if (const int index = find_job_gate_ticket(tickets, row.job_id); index >= 0)
            {
                return index + 1;
            }
            const std::string key = Orchestrator::gate_ticket_key_from_utc(row.queued_at);
            const int ahead = key.empty() ? static_cast<int>(tickets.size()) : Orchestrator::gate_tickets_ahead_of_key(tickets, key);
            return ahead + 1 + std::max(0, slot_position - 1);
        }

        [[nodiscard]] nlohmann::json build_job_row_json(const Storage::BuildJobRow& row)
        {
            nlohmann::json targets = nlohmann::json::array();
            if (!row.targets_json.empty())
            {
                targets = nlohmann::json::parse(row.targets_json, /*cb=*/nullptr, /*allow_exceptions=*/false);
                if (!targets.is_array())
                {
                    targets = nlohmann::json::array();
                }
            }
            nlohmann::json summary = nullptr;
            if (!row.summary_json.empty())
            {
                summary = nlohmann::json::parse(row.summary_json, /*cb=*/nullptr, /*allow_exceptions=*/false);
                if (summary.is_discarded())
                {
                    summary = nullptr;
                }
            }
            // canary_result is raw JSON TEXT (Storage stays JSON-free,
            // same convention as summary_json above): {"status":
            // "identical"} or {"status":"mismatch","file":"<path>"}. "" (a
            // queued row, or a rerun child that never gets its own canary)
            // surfaces as null.
            nlohmann::json canary = nullptr;
            if (!row.canary_result.empty())
            {
                canary = nlohmann::json::parse(row.canary_result, /*cb=*/nullptr, /*allow_exceptions=*/false);
                if (canary.is_discarded())
                {
                    canary = nullptr;
                }
            }
            // 0 = running (or any other status; the scheduler's own FIFO
            // only ever holds 'queued' jobs) per the task body's own
            // wording. Computed fresh from BuildJobScheduler's live
            // in-memory state every call -- never persisted on the row
            // itself, since queue order is purely an in-process
            // scheduling fact, not a durable one.
            int queue_position = 0;
            if (row.status == "queued")
            {
                queue_position = Orchestrator::BuildJobScheduler::instance().queue_position(
                    job_class_for_action(row.action), scheduler_key_for_row(row), row.job_id);
            }
            // For a queued top-level test|all
            // row `queuePosition` is the MACHINE-WIDE gate position (ticket
            // order across every process, bare operator and manual taker);
            // `slotPosition` keeps the per-process scheduler meaning.
            const int slot_position = queue_position;
            nlohmann::json gate_ticket = nullptr;
            bool queued_reader_ticket = false; // A queued row whose own ticket is a concurrent-phase reader's
            if (row.status == "queued" && row_takes_gate_lock(row))
            {
                const auto tickets = read_live_gate_tickets();
                queue_position = machine_gate_position(row, slot_position, tickets);
                if (const int index = find_job_gate_ticket(tickets, row.job_id); index >= 0)
                {
                    gate_ticket = tickets[static_cast<std::size_t>(index)].key;
                    queued_reader_ticket = is_reader_gate_ticket(tickets[static_cast<std::size_t>(index)]);
                }
            }
            bool you_are_next = queue_position == 1 && row_takes_gate_lock(row);

            // Which
            // phase a phased test job is in, and its phase records. In THIS
            // process: the job thread's own published state (exact). A row
            // another process runs: derived from the machine-wide files (a
            // slot = concurrent, a phase=exclusive ticket = queued for the
            // exclusive phase, the lock naming it = exclusive). A finished
            // row carries summary.phases.
            nlohmann::json phase = nullptr;
            nlohmann::json phase_detail = nullptr;
            nlohmann::json phases = nullptr;
            // Only a LIVE row reads the job thread's published state: the row
            // goes terminal (with summary.phases) before the thread's verdict
            // / attestation tail clears that state -- proven: a terminal row
            // read in between reported one stale phase record.
            const bool live_row = row.status == "queued" || row.status == "running";
            if (auto state = live_row ? Orchestrator::BuildJobRegistry::instance().job_phase(row.job_id) : std::nullopt)
            {
                phase = state->current;
                phase_detail = state->detail.empty() ? nlohmann::json(nullptr) : nlohmann::json(state->detail);
                phases = nlohmann::json::parse(state->phases_json, nullptr, /*allow_exceptions=*/false);
                if (phases.is_discarded())
                {
                    phases = nullptr;
                }
            }
            else if (row.status == "running" && row.action == "test" && row.attempt_of.empty())
            {
                const std::filesystem::path gate_dir = Orchestrator::resolve_gate_lock_dir().value;
                const std::string marker = Orchestrator::daemon_gate_lock_owner_marker(row.job_id);
                for (const auto& slot : Orchestrator::list_gate_slots(Orchestrator::gate_slot_dir(gate_dir), /*prune=*/false))
                {
                    if (slot.owner.starts_with(marker))
                    {
                        phase = "concurrent";
                    }
                }
                if (phase.is_null())
                {
                    const auto owner = Orchestrator::read_gate_lock_owner(gate_dir);
                    if (owner && owner->starts_with(marker) && owner->find(" phase=exclusive") != std::string::npos)
                    {
                        phase = "exclusive";
                    }
                }
            }
            if (phase.is_null() && queued_reader_ticket)
            {
                phase = "concurrent-queued"; // another process's job, waiting for its concurrent phase
            }
            if (phases.is_null() && summary.is_object() && summary.contains("phases"))
            {
                phases = summary.at("phases");
            }
            // A running phased job queued for its exclusive phase has a
            // machine-wide gate position too -- and one waiting for
            // its CONCURRENT phase after a web/desktop phase holds a reader
            // ticket: concurrent-queued, never exclusive-queued.
            nlohmann::json gate_position = nullptr;
            if (row.status == "running" && row.action == "test" && row.attempt_of.empty())
            {
                const auto tickets = read_live_gate_tickets();
                if (const int index = find_job_gate_ticket(tickets, row.job_id); index >= 0)
                {
                    gate_position = index + 1;
                    gate_ticket = tickets[static_cast<std::size_t>(index)].key;
                    if (phase.is_null())
                    {
                        phase = is_reader_gate_ticket(tickets[static_cast<std::size_t>(index)]) ? "concurrent-queued" : "exclusive-queued";
                    }
                    you_are_next = index == 0;
                }
            }
            // Which tier a test row is: "full" (the
            // gate, the only attestation candidate) | "quick" | "touched";
            // webtest rows "web" | "browser"; null for configure/build/all.
            nlohmann::json scope = nullptr;
            if (row.action == "test")
            {
                scope = std::string(TestScope::to_string(test_scope_of_row(row)));
            }
            else if (row.action == "webtest")
            {
                scope = web_test_scope_of_row(row).browser ? "browser" : "web";
            }
            return nlohmann::json{
                {"scope", scope},
                {"phase", phase},
                {"phaseDetail", phase_detail},
                {"phases", phases},
                {"gatePosition", gate_position},
                {"slotPosition", slot_position},
                {"gateTicket", gate_ticket},
                {"youAreNext", you_are_next},
                {"jobId", row.job_id},
                {"sessionId", row.session_id},
                {"originKind", row.origin_kind},
                {"originId", row.origin_id},
                {"repoId", row.repo_id.has_value() ? nlohmann::json(*row.repo_id) : nlohmann::json(nullptr)},
                {"workingDir", row.working_dir},
                {"runner", row.runner},
                {"action", row.action},
                {"system", row.system},
                {"targets", targets},
                {"headSha", row.head_sha},
                {"status", row.status},
                {"osPid", row.os_pid.has_value() ? nlohmann::json(*row.os_pid) : nlohmann::json(nullptr)},
                {"imagePath", row.image_path},
                {"logPath", row.log_path},
                {"queuedAt", row.queued_at},
                {"startedAt", row.started_at},
                {"finishedAt", row.finished_at},
                {"exitCode", row.exit_code.has_value() ? nlohmann::json(*row.exit_code) : nlohmann::json(nullptr)},
                {"summary", summary},
                {"verdict", row.verdict.empty() ? nlohmann::json(nullptr) : nlohmann::json(row.verdict)},
                {"queuePosition", queue_position},
                {"canary", canary},
            };
        }

        // ------------------------------------------------------------------
        // ENV RULE: a job's
        // child environment is BUILT, not inherited. Every action
        // (configure|build|test|all) spawns against a freshly constructed
        // block, never the daemon's own ambient environment verbatim — the
        // a child that inherited KAARNE_PROJECT_ROOT/KAARNE_DAEMON_URL/
        // KAARNE_DAEMON_TOKEN/KAARNE_AGENT_SESSION_ID would point at the real
        // roots and the real daemon, and could write into the LIVE DB.
        //
        // REMOVED (AgentProcess::spawn's own new env_removals — genuinely
        // absent, not merely blanked): KAARNE_DAEMON_URL, KAARNE_DAEMON_
        // TOKEN, KAARNE_AGENT_SESSION_ID — the daemon triple a child could
        // otherwise use to talk back to kaarned AS the calling session.
        //
        // SET: KAARNE_PROJECT_ROOT to the worktree this job actually builds
        // (never whatever KAARNE_PROJECT_ROOT the daemon process itself
        // happens to be running under); KAARNE_HOME/KAARNE_WORKTREES_ROOT/
        // KAARNE_BUILD_ROOT/KAARNE_CACHE_ROOT/KAARNE_QUICK_CHAT_ROOT to five
        // fresh subdirectories of one per-job scratch tree (build_root()/
        // tmp/<short jobId>, else %TEMP%/kaarne-job-<jobId> — see
        // claim_build_root_job_scratch below) — created before spawn, removed after
        // the process exits (this job's own caller, run_build_job_in_
        // background, owns that lifecycle end-to-end).
        //
        // This costs the configure/build path NOTHING: kaarne-build.bat/.sh
        // and CMakeUserPresets.json carry the central build dir, cache
        // root, sccache triple, and CPM_SOURCE_CACHE as ABSOLUTE paths
        // baked in at provisioning time (write_cmake_user_presets/
        // write_build_launchers, Worktree.cpp) — neither generator ever
        // reads KAARNE_BUILD_ROOT/KAARNE_CACHE_ROOT back out of the
        // environment to resolve those paths, so redirecting the five
        // roots here changes nothing about where an ordinary build/
        // configure actually writes (a worktree test
        // pins this: the generated launcher's configure/build section
        // carries no `%KAARNE_*ROOT%`/`$KAARNE_*ROOT` expansion at all — only
        // the SEPARATE kaarne_ensure_test_isolation self-heal block, used
        // only by the test step, ever reads those names back). It DOES
        // matter for `test`: a stub or real test command that spawns its
        // own kaarne.exe/kaarne_tests.exe resolves KAARNE_HOME (RootsConfig.
        // hpp's own kaarne_home_dir()) to this job's scratch tree, never the
        // real ~/.kaarne — config.json and the live DB are simply
        // unreachable from there.
        //
        // NAMES: everything SET or REMOVED here is named KAARNE_<X>, one spelling. An override's
        // name is NEVER listed in the removals: the seam (AgentProcess::spawn, Brand.hpp CHILD ENVIRONMENTS) applies
        // the removals after the overrides, and the value would be gone.
        //
        // Process ownership tracking of this job's own os_pid/image is
        // separate — this
        // struct/function deliberately doesn't assume any of that exists,
        // only the environment-construction seam it can layer onto.
        struct BuildJobEnvironment
        {
            std::filesystem::path scratch_root;
            std::vector<std::pair<std::string, std::string>> overrides;
            std::vector<std::string> removals;
        };

        // a test job's temp tree lives on the BUILD ROOT's volume (C:\Projects\ws\
        // build), not the C: temp dir -- a 6400-append
        // server.log case takes 4.8-6.5 s (>10 s loaded) on C: vs ~1.5 s on
        // D:. The scratch root becomes build_root()/tmp/<first 11 chars of
        // the job id> ("bj_" + 8 hex, the short form logs already use), and
        // a test/all child gets TEMP=TMP=<scratch root>/tmp.
        //
        // Why the SHORT id and the length budget: kaarne_tests.exe makes its
        // private root <TEMP>\kr_<pid> and only when that is <= 44 chars
        // (tests/main.cpp kMaxRunRootChars -- the MAX_PATH budget its
        // worktree fixtures were proved green under). 34 = 44 - "\kr_" -
        // a 6-digit pid: a 14-character root (the former build root) + \tmp\bj_xxxxxxxx\tmp is exactly 34.
        // A longer build root (e.g. the <home>\.kaarne\build default) falls
        // back to today's behaviour instead of lengthening every test path.
        //
        // Lifetime: no new deletion code -- run_to_completion's scratch_
        // cleanup removes scratch_root on every exit path, exactly as it
        // did under %TEMP%. There is NO orphan sweep for either location
        // (kaarne-job-* under %TEMP% or build_root()/tmp/*): a daemon that
        // dies mid-job leaves that job's scratch tree behind, as before.
        // The census (Worktree.cpp enumerate_build_dirs) sees build_root()/
        // tmp/bj_* as non-canonical Cmake candidates -- exempt from the
        // automatic budget reap, so a live job's tree is never evicted.
        constexpr std::size_t kDefaultBuildJobTempMaxChars = 34;
        std::atomic<std::size_t> build_job_temp_max_chars_for_test{0};

        // The build-root scratch root for `job_id`, freshly created by THIS
        // call (create_directory is false for an existing directory, so a
        // name already taken -- an orphan, or a colliding short id -- is
        // never shared and later removed under another job), or nullopt:
        // no build root, over the length budget, or not creatable. The
        // caller then falls back to temp_directory_path() exactly as before.
        // A claimed root gets a job-temp manifest
        // (label = the job id, owner = the job's working dir); best-effort,
        // a failure is only logged and the claim stands.
        [[nodiscard]] std::optional<std::filesystem::path> claim_build_root_job_scratch(
            const std::string& job_id, const std::filesystem::path& working_dir)
        {
            const std::filesystem::path root = Orchestrator::build_root();
            if (root.empty())
            {
                return std::nullopt;
            }
            const std::filesystem::path scratch = (root / "tmp" / job_id.substr(0, 11)).lexically_normal();
            const std::size_t override_chars = build_job_temp_max_chars_for_test.load();
            const std::size_t budget = override_chars > 0 ? override_chars : kDefaultBuildJobTempMaxChars;
            if ((scratch / "tmp").native().size() > budget)
            {
                return std::nullopt;
            }
            std::error_code ec;
            std::filesystem::create_directories(scratch.parent_path(), ec);
            ec.clear();
            if (!std::filesystem::create_directory(scratch, ec) || ec)
            {
                return std::nullopt;
            }
            (void)Orchestrator::record_dir_manifest(scratch,
                Orchestrator::DirManifestSpec{.kind = Orchestrator::DirKind::JobTemp,
                    .made_by = Orchestrator::DirMadeBy::Daemon,
                    .owner_working_dir = working_dir,
                    .label = job_id},
                "claim_build_root_job_scratch");
            return scratch;
        }

        // TEST-ESCAPE false-abort: `action` is
        // needed here because a TEST job (action=="test", or the embedded
        // test step of action=="all") spawns a child that eventually runs
        // this repo's own test binary, which enforces tests/support/
        // env_isolation_guard.hpp's own TEST-ESCAPE guard — every one of
        // the six KAARNE_* roots it reads back out of ITS OWN environment
        // must resolve under the process temp dir or under an explicit
        // KAARNE_TEST_ROOT. KAARNE_PROJECT_ROOT must therefore not be set to
        // `working_dir` (the real worktree) unconditionally — that is correct for
        // configure/build (the .bat's configure/build steps never read
        // this env var back; they operate off the spawn's own cwd, which
        // IS `working_dir` regardless of this override) but exactly the
        // real machine root the guard exists to refuse for a TEST job. Only
        // configure/build keep KAARNE_PROJECT_ROOT pointed at the real
        // worktree; a TEST (or ALL, which ends with the same test step in
        // the SAME child environment) gets it redirected under this job's
        // own scratch tree instead, mirroring how the other five roots are
        // already redirected. KAARNE_TEST_ROOT itself is set explicitly
        // (rather than relying solely on scratch_root already resolving
        // under the OS temp dir) so the redirection is self-documenting
        // and independently verifiable by a caller/test, matching the
        // guard's own documented escape hatch.
        //
        // `storage` is the job config's
        // test storage backend: the snapshot of the calling session's debug
        // override taken when the job was created (default sqlite). It is
        // applied here for EVERY action: KAARNE_TEST_STORAGE is always SET
        // (sqlite when there is no override, so an inherited value never leaks
        // in) and KAARNE_PG_ROOT is set for postgres only, removed otherwise.
        // selects the launcher's build configuration; only a job's own `config` argument sets it.
        inline constexpr std::string_view kBuildConfigEnv = "KAARNE_BUILD_CONFIG";

        [[nodiscard]] BuildJobEnvironment build_job_environment(const std::string& job_id, const std::filesystem::path& working_dir,
            const std::string& action, const BuildStorage::Selection& storage)
        {
            const bool needs_test_isolation = (action == "test" || action == "all");

            BuildJobEnvironment env;
            const std::optional<std::filesystem::path> build_root_scratch = claim_build_root_job_scratch(job_id, working_dir);
            env.scratch_root = build_root_scratch ? *build_root_scratch : std::filesystem::temp_directory_path() / ("kaarne-job-" + job_id);
            const std::filesystem::path home_dir = env.scratch_root / "home";
            const std::filesystem::path worktrees_dir = env.scratch_root / "worktrees";
            const std::filesystem::path build_dir = env.scratch_root / "build";
            const std::filesystem::path cache_dir = env.scratch_root / "cache";
            const std::filesystem::path quick_chat_dir = env.scratch_root / "quickchat";
            const std::filesystem::path project_dir = env.scratch_root / "project";
            const std::filesystem::path repo_dir = env.scratch_root / "repo";

            // Best-effort, same tolerance build_job_log_dir's own
            // create_directories call has — a locked/racing directory
            // creation here is hazard-avoidance, not something this
            // function's caller should hinge its own success on: a scratch
            // dir that failed to pre-exist just means the spawned child
            // (or RootsConfig.hpp's own kaarne_home_dir()) creates it lazily
            // instead, same as a first run against any KAARNE_HOME.
            std::error_code dir_ec;
            std::filesystem::create_directories(home_dir, dir_ec);
            dir_ec.clear();
            std::filesystem::create_directories(worktrees_dir, dir_ec);
            dir_ec.clear();
            std::filesystem::create_directories(build_dir, dir_ec);
            dir_ec.clear();
            std::filesystem::create_directories(cache_dir, dir_ec);
            dir_ec.clear();
            std::filesystem::create_directories(quick_chat_dir, dir_ec);
            if (needs_test_isolation)
            {
                dir_ec.clear();
                std::filesystem::create_directories(project_dir, dir_ec);
                dir_ec.clear();
                std::filesystem::create_directories(repo_dir, dir_ec);
            }

            env.overrides = {
                {"KAARNE_PROJECT_ROOT", kaarne::utf8_string(needs_test_isolation ? project_dir : working_dir)},
                {"KAARNE_HOME", kaarne::utf8_string(home_dir)},
                {"KAARNE_WORKTREES_ROOT", kaarne::utf8_string(worktrees_dir)},
                {"KAARNE_BUILD_ROOT", kaarne::utf8_string(build_dir)},
                {"KAARNE_CACHE_ROOT", kaarne::utf8_string(cache_dir)},
                {"KAARNE_QUICK_CHAT_ROOT", kaarne::utf8_string(quick_chat_dir)},
            };
            // KAARNE_REPO_ROOT is never
            // inherited. A Codex session's nested Kaarne carries the primary
            // checkout there (CodexLaunchOverrides.cpp: mcp_servers.kaarne.env,
            // the shared-DB anchor), and the launcher keeps an inherited value
            // once KAARNE_TEST_ROOT is set, so the TEST-ESCAPE guard would abort
            // every phase. test/all: under the scratch tree like
            // KAARNE_PROJECT_ROOT; configure/build: removed, so KAARNE_PROJECT_
            // ROOT (the worktree) is the anchor there, as for a Claude session.
            if (needs_test_isolation)
            {
                env.overrides.emplace_back("KAARNE_REPO_ROOT", kaarne::utf8_string(repo_dir));
                env.overrides.emplace_back("KAARNE_TEST_ROOT", kaarne::utf8_string(env.scratch_root));
            }
            // TEMP/TMP only for a test/all child
            // (the one that runs the suite) and only on the build-root
            // branch; the fallback leaves the inherited TEMP alone, exactly
            // as before. Not for configure/build: a sccache server that a
            // compile autostarts outlives the job and would keep a TEMP the
            // job then deletes. KAARNE_TEST_REAL_TEMP (tests/support/
            // msys_temp.hpp) pins the "real" temp a guard-script bash gets
            // to the daemon's own temp, so no bash anchors the machine's
            // MSYS /tmp mount on this soon-deleted dir --
            // an already-inherited value (a daemon inside kaarne_tests.exe)
            // is left to flow through untouched.
            if (needs_test_isolation && build_root_scratch)
            {
                const std::filesystem::path temp_dir = env.scratch_root / "tmp";
                dir_ec.clear();
                std::filesystem::create_directories(temp_dir, dir_ec);
                // Every name this OS's programs read
                // their temp from -- TEMP, TMP (Windows, unchanged), plus
                // TMPDIR on POSIX, where TEMP/TMP alone left the suite on /tmp.
                for (const auto& name : Platform::temp_dir_env_names())
                {
                    env.overrides.emplace_back(name, kaarne::utf8_string(temp_dir));
                }
                if (const auto inherited = kaarne::brand_env("TEST_REAL_TEMP"); !inherited || inherited->empty())
                {
                    std::error_code temp_ec;
                    std::filesystem::path real_temp = std::filesystem::temp_directory_path(temp_ec);
                    if (!temp_ec && !real_temp.empty())
                    {
                        if (!real_temp.has_filename())
                        {
                            real_temp = real_temp.parent_path();
                        }
                        env.overrides.emplace_back("KAARNE_TEST_REAL_TEMP", kaarne::utf8_string(real_temp));
                    }
                }
            }
            // KAARNE_BUILD_CONFIG: only the job's own `config` argument (an
            // override, applied after the removals) may select a build configuration -- never
            // a value the daemon itself happens to have inherited.
            env.removals = {"KAARNE_DAEMON_URL", "KAARNE_DAEMON_TOKEN", "KAARNE_AGENT_SESSION_ID", std::string(kBuildConfigEnv)};
            if (!needs_test_isolation)
            {
                env.removals.emplace_back("KAARNE_REPO_ROOT");
            }
            for (auto& override_pair : BuildStorage::env_overrides(storage, action))
            {
                env.overrides.push_back(std::move(override_pair));
            }
            for (auto& removal : BuildStorage::env_removals(storage, action))
            {
                env.removals.push_back(std::move(removal));
            }
            return env;
        }

        // The REAL running image for a
        // just-spawned build job's os_pid, queried the same way the
        // stop_by_pid guard does (AgentSessionStore.cpp) — QueryFullProcess
        // ImageNameW against a freshly-opened PROCESS_QUERY_LIMITED_
        // INFORMATION handle. NOT ctx.launcher_path (a script path, never
        // an actual running image) — the process this codebase actually
        // spawns is `cmd.exe /c "<launcher> ..."` (this file's own
        // run_build_job_in_background, below), so the real answer here is
        // %ComSpec%'s own resolved path, not the launcher script string
        // once stored in this column as a placeholder (see this
        // file's own top-of-file ENV RULE comment). This is what makes stop_build_
        // job_by_pid's own pid-reuse guard (BuildJobStore.cpp) meaningful
        // at all — comparing a live process's image against a SCRIPT path
        // would refuse every real cancel, never matching anything.
        // Best-effort: a failure here (a permissions boundary, a process
        // that already exited in the brief window between spawn() and
        // this call) leaves the row's image_path empty rather than
        // failing the whole job — a subsequent stop_build_job_by_pid call
        // against an empty image_path is refused outright (that function's
        // own guard), the same fail-safe (never fail-open) tier as every
        // other pid-reuse guard in this codebase.
        //
        // Platform::process_image_path -- the same OpenProcess(QUERY_LIMITED) +
        // QueryFullProcessImageNameW on Windows, /proc/<pid>/exe on POSIX (was an always-empty stub there).
        [[nodiscard]] std::string query_running_process_image_path(long long pid)
        {
            return Platform::process_image_path(pid);
        }

        // ------------------------------------------------------------------
        // The session-mailbox seam `build` needs for two things:
        // (1) action="wait"'s (and every other bounded `wait` on this
        //     tool's) message-interruptible long-poll — the SAME
        //     enter_wait/take_wait_messages/exit_wait interrupt-and-send
        //     window orchestrator(action="wait") opens
        //     (AgentSessionRegistry.hpp's own header comments), so a message
        //     sent to a session blocked here returns the call early with
        //     reason="message" instead of sitting out the whole timeout;
        // (2) the "build job <id> started|finished" notification a job
        //     thread sends to its OWNING session via queue_message — which
        //     lands in that session's open wait window (orchestrator wait
        //     OR build wait, woken with reason="message") when there is
        //     one, and otherwise goes through the registry's ordinary
        //     FollowUpQueue/SessionDelivery path like any other
        //     `orchestrator send`.
        //
        // WHY a proxy branch at all: a spawned agent session's `build`
        // call is served by that session's own NESTED stdio kaarne.exe
        // (KAARNE_AGENT_SESSION_ID set), whose own AgentSessionRegistry is
        // an empty per-process instance — the session's live process, its
        // FollowUpQueue and its wait window all live in the DAEMON's
        // registry (the single-owner-spawning rule,
        // RegistryProxyClient.hpp's own file comment). Same dispatch rule
        // ToolsOrchestrator.cpp's should_proxy_to_daemon uses, verbatim:
        // proxy when the calling session id AND the daemon coordinates are
        // all known, otherwise the local registry (the daemon itself, and
        // every direct-handler test built on Server::create). Duplicated
        // here rather than exported from ToolsOrchestrator.cpp — this
        // codebase's own "small file-local duplicate" convention (this
        // file's own helper-section comment above) — and deliberately
        // WITHOUT those helpers' own per-call UnlockForSlowIo: every caller
        // below is either the wait loop (which already holds ONE
        // UnlockForSlowIo across its whole body — a second, nested one
        // would unlock a mutex this thread no longer owns) or a job thread
        // (which never held dispatch_mutex_ in the first place).
        //
        // LOCK DISCIPLINE: nothing
        // here ever runs inside a write_queue job, and nothing here holds
        // AgentSessionRegistry::mutex_ itself — every call goes through the
        // registry's own public methods, which take and release mutex_
        // internally under their own documented discipline
        // (queue_message's SessionDelivery exception included). A job
        // thread calling queue_message is the same shape as the
        // dispatching thread's own `orchestrator send` calling it: a
        // non-writer thread, holding no other lock.
        // ------------------------------------------------------------------

        struct SessionMailboxRoute
        {
            std::string session_id; // "" = no session — every operation below is a no-op
            std::optional<std::string> daemon_url;
            std::optional<std::string> daemon_token;
            Orchestrator::AgentSessionRegistry* local_registry = nullptr;

            [[nodiscard]] bool proxied() const { return !session_id.empty() && daemon_url.has_value() && daemon_token.has_value(); }
            [[nodiscard]] bool usable() const { return !session_id.empty() && (proxied() || local_registry != nullptr); }
        };

        // `session_id` is the session this route talks ABOUT (the calling
        // session for a wait window, the job's OWNER for a notification);
        // the proxy-vs-local decision always keys off whether THIS process
        // is a nested per-session one (deps.own_agent_session_id set) with
        // daemon coordinates — same predicate should_proxy_to_daemon uses.
        [[nodiscard]] SessionMailboxRoute mailbox_route_for(const ToolDeps& deps, std::string session_id)
        {
            SessionMailboxRoute route;
            route.session_id = std::move(session_id);
            if (deps.own_agent_session_id.has_value() && deps.daemon_url.has_value() && deps.daemon_token.has_value())
            {
                route.daemon_url = deps.daemon_url;
                route.daemon_token = deps.daemon_token;
            }
            route.local_registry = deps.agent_session_registry;
            return route;
        }

        [[nodiscard]] std::expected<void, Error> route_queue_message(const SessionMailboxRoute& route, const std::string& text)
        {
            if (route.proxied())
            {
                return Orchestrator::proxy_queue_message(*route.daemon_url, *route.daemon_token, route.session_id, text);
            }
            if (route.local_registry == nullptr || route.session_id.empty())
            {
                return std::unexpected(Error{.code = 0, .message = "no session mailbox route (no registry wired, no daemon coordinates)"});
            }
            return route.local_registry->queue_message(route.session_id, text);
        }

        void route_enter_wait(const SessionMailboxRoute& route, std::chrono::system_clock::time_point deadline)
        {
            if (route.proxied())
            {
                (void)Orchestrator::proxy_enter_wait(*route.daemon_url, *route.daemon_token, route.session_id, deadline);
                return;
            }
            if (route.local_registry != nullptr && !route.session_id.empty())
            {
                route.local_registry->enter_wait(route.session_id, deadline);
            }
        }

        // Best-effort, same "a transport failure reads as nothing pending"
        // convention ToolsOrchestrator.cpp's registry_exit_wait/
        // registry_take_wait_messages already use.
        [[nodiscard]] std::vector<std::string> route_exit_wait(const SessionMailboxRoute& route)
        {
            if (route.proxied())
            {
                return Orchestrator::proxy_exit_wait(*route.daemon_url, *route.daemon_token, route.session_id).value_or(std::vector<std::string>{});
            }
            if (route.local_registry != nullptr && !route.session_id.empty())
            {
                return route.local_registry->exit_wait(route.session_id);
            }
            return {};
        }

        // The DETAILED take (same single pop as the
        // plain one; proxied through the same GET .../wait/messages route,
        // reading its additive `details` array), so a build wait's
        // reason="message" result carries from/threadId/attachments and the
        // same ACTION_REQUIRED shape as orchestrator(action=wait).
        [[nodiscard]] std::vector<WaitMessage> route_take_wait_messages_detailed(const SessionMailboxRoute& route)
        {
            if (route.proxied())
            {
                return Orchestrator::proxy_take_wait_messages_detailed(*route.daemon_url, *route.daemon_token, route.session_id)
                    .value_or(std::vector<WaitMessage>{});
            }
            if (route.local_registry != nullptr && !route.session_id.empty())
            {
                return route.local_registry->take_wait_messages_detailed(route.session_id);
            }
            return {};
        }

        // The build wait's side of a
        // receipt-publishing (Codex) session's durable wait-result handoff,
        // same proxied-vs-local split as the route_* helpers above. NO
        // UnlockForSlowIo here: wait_for_build_job's whole loop already runs
        // under one (a nested one would unlock a mutex this thread no longer
        // owns). See ToolsOrchestrator.cpp's CodexToolWaitGuard and
        // AgentSessionRegistry::open_tool_wait for the contract.
        [[nodiscard]] std::expected<std::string, Error> route_open_tool_wait(const SessionMailboxRoute& route, std::chrono::milliseconds timeout)
        {
            if (route.proxied())
            {
                return Orchestrator::proxy_open_tool_wait(*route.daemon_url, *route.daemon_token, route.session_id, timeout);
            }
            if (route.local_registry != nullptr && !route.session_id.empty())
            {
                return route.local_registry->open_tool_wait(route.session_id, timeout);
            }
            return std::unexpected(Error{.code = static_cast<int>(Orchestrator::AgentSessionRegistry::ToolWaitErrorKind::Unsupported),
                .message = "no session tool-wait route"});
        }

        [[nodiscard]] std::expected<std::vector<Orchestrator::AgentSessionRegistry::ToolWaitReserved>, Error> route_reserve_tool_wait(
            const SessionMailboxRoute& route, const std::string& handle)
        {
            if (route.proxied())
            {
                return Orchestrator::proxy_reserve_tool_wait(*route.daemon_url, *route.daemon_token, route.session_id, handle);
            }
            return route.local_registry->reserve_tool_wait(route.session_id, handle);
        }

        [[nodiscard]] std::expected<nlohmann::json, Error> route_prepare_tool_result(
            const SessionMailboxRoute& route, const std::string& handle, const nlohmann::json& result)
        {
            auto prepared = route.proxied()
                ? Orchestrator::proxy_prepare_tool_result(*route.daemon_url, *route.daemon_token, route.session_id, handle, result.dump())
                : route.local_registry->prepare_tool_result(route.session_id, handle, result.dump());
            if (!prepared)
            {
                return std::unexpected(prepared.error());
            }
            auto parsed = nlohmann::json::parse(*prepared, nullptr, false);
            if (!parsed.is_object())
            {
                return std::unexpected(Error{.code = 0, .message = "the owner returned an unrecognized prepared tool result"});
            }
            return parsed;
        }

        void route_close_tool_wait(const SessionMailboxRoute& route, const std::string& handle)
        {
            if (route.proxied())
            {
                (void)Orchestrator::proxy_close_tool_wait(*route.daemon_url, *route.daemon_token, route.session_id, handle);
            }
            else if (route.local_registry != nullptr && !route.session_id.empty())
            {
                (void)route.local_registry->close_tool_wait(route.session_id, handle);
            }
        }

        // Every notification line this file sends starts with exactly this
        // prefix (build_job_notification_prefix(job_id)) — the one shape
        // wait_for_build_job below recognizes as "a notification about the
        // very job I'm already polling", i.e. redundant with the DB row it
        // re-reads on the same tick, never a reason to return early.
        [[nodiscard]] std::string build_job_notification_prefix(const std::string& job_id)
        {
            return "build job " + job_id + " ";
        }

        // process-local record of "session S is, right now,
        // inside a bounded build wait on job J" — lets a job thread skip
        // notifying its OWNER about a transition that owner is already
        // blocked on (the owner's wait re-reads the row from the DB on its
        // next tick; a notification would only be redundant, and — landing
        // after the wait returned — would otherwise surface later as a
        // stray follow-up turn). Process-local is enough for the case that
        // matters: an owner's own wait and its own job thread both live in
        // the SAME nested per-session kaarne.exe (the process that served
        // the owner's `build` call spawned the thread). A waiter in some
        // OTHER process (a lead waiting on a worker's job) is never
        // registered here and never suppresses anything — the worst case
        // there is one redundant notification, never a lost one.
        //
        // NEVER-LOST ARGUMENT (all three operations serialize on m_): a job
        // thread always writes the row transition to the DB BEFORE calling
        // should_notify(). A waiter always calls remove() BEFORE its own
        // final DB re-read (wait_for_build_job's finish()). So either
        // should_notify() ran before remove() — it saw the waiter, skipped,
        // and the waiter's final re-read (after remove(), hence after the
        // DB write) returns the transition — or it ran after remove() and
        // the notification is sent normally. The notification is never
        // skipped while the waiter can still miss the state it announces.
        class BuildWaiterTracker
        {
        public:
            [[nodiscard]] static BuildWaiterTracker& instance()
            {
                static BuildWaiterTracker tracker;
                return tracker;
            }

            void add(const std::string& job_id, const std::string& session_id)
            {
                const std::lock_guard<std::mutex> lock(m_);
                ++waiters_[{job_id, session_id}];
            }

            void remove(const std::string& job_id, const std::string& session_id)
            {
                const std::lock_guard<std::mutex> lock(m_);
                auto it = waiters_.find({job_id, session_id});
                if (it != waiters_.end() && --it->second <= 0)
                {
                    waiters_.erase(it);
                }
            }

            [[nodiscard]] bool owner_is_waiting(const std::string& job_id, const std::string& owner_session_id)
            {
                const std::lock_guard<std::mutex> lock(m_);
                return waiters_.contains({job_id, owner_session_id});
            }

        private:
            std::mutex m_;
            std::map<std::pair<std::string, std::string>, int> waiters_;
        };

        // RAII registration with an explicit early release() — the wait
        // loop MUST release before its final DB re-read (the never-lost
        // argument above), not merely at scope exit.
        class BuildWaiterRegistration
        {
        public:
            BuildWaiterRegistration(std::string job_id, std::string session_id)
                : job_id_(std::move(job_id)), session_id_(std::move(session_id)), active_(!session_id_.empty())
            {
                if (active_)
                {
                    BuildWaiterTracker::instance().add(job_id_, session_id_);
                }
            }
            BuildWaiterRegistration(const BuildWaiterRegistration&) = delete;
            BuildWaiterRegistration& operator=(const BuildWaiterRegistration&) = delete;
            ~BuildWaiterRegistration() { release(); }
            void release()
            {
                if (active_)
                {
                    BuildWaiterTracker::instance().remove(job_id_, session_id_);
                    active_ = false;
                }
            }

        private:
            std::string job_id_;
            std::string session_id_;
            bool active_;
        };

        // Where a job thread sends its owner's started/finished lines.
        // Captured ONCE at spawn time (handle_build_run_action), by value —
        // the job thread has no ToolDeps of its own. `route.session_id`
        // empty (the bare operator, no owning session) or `enabled` false
        // (the caller passed notify=false) means no notification at all.
        struct BuildJobNotifyTarget
        {
            SessionMailboxRoute route;
            bool enabled = false;
        };

        // Job-thread side of the owner notification. Never throws, never fails the job: a
        // delivery failure (the owner session already exited, the daemon
        // unreachable) is one std::cerr line, same tier as this file's own
        // origin-task-note failure log. MUST be called only after the row
        // transition it announces is already durably written (the never-
        // lost argument on BuildWaiterTracker above depends on it).
        void notify_build_job_owner(const BuildJobNotifyTarget& target, const std::string& job_id, const std::string& text)
        {
            if (!target.enabled || !target.route.usable())
            {
                return;
            }
            if (BuildWaiterTracker::instance().owner_is_waiting(job_id, target.route.session_id))
            {
                return;
            }
            if (auto sent = route_queue_message(target.route, text); !sent)
            {
                std::cerr << "Kaarne: build job " << job_id << " notification to session " << target.route.session_id
                          << " not delivered: " << sent.error().message << std::endl;
            }
        }

        // ------------------------------------------------------------------
        // The background job itself.
        // ------------------------------------------------------------------

        // One held
        // machine-wide gate lock (BuildJobRegistry.hpp's gate-lock section).
        // Owned by exactly one job thread (a local in run_build_job_in_
        // background); rerun children reach it through BuildJobSpawnContext::
        // gate_hold (a non-owning pointer valid for that thread's lifetime).
        // release() removes the dir ONLY if owner.txt still names this job
        // (release_gate_lock_if_owned), and runs on every exit path via the
        // destructor.
        struct GateLockHold
        {
            std::filesystem::path dir;
            std::string job_id;
            std::string session_id;
            // "exclusive" for a phased job (owner.txt then
            // names the phase the lock is held for); "" otherwise.
            std::string phase;
            bool held = false;
            // The reclaim this job took the lock after
            // (claim_unreported_gate_lock_reclaim), written once into the
            // job's own log by the first run_job_to_completion under it.
            mutable std::string log_note;

            GateLockHold() = default;
            GateLockHold(const GateLockHold&) = delete;
            GateLockHold& operator=(const GateLockHold&) = delete;
            ~GateLockHold() { release(); }

            // Rewrites owner.txt's pid= -- the running child while one runs,
            // this hosting process between children (so the manual stale
            // rule, "pid dead AND no kaarne_tests.exe", never fires on a
            // gate that is genuinely still in progress).
            void set_owner_pid(long long pid) const
            {
                if (held)
                {
                    (void)Orchestrator::write_gate_lock_owner(dir, Orchestrator::format_daemon_gate_lock_owner(job_id, session_id, pid, phase));
                }
            }

            void release()
            {
                if (held)
                {
                    held = false;
                    if (!Orchestrator::release_gate_lock_if_owned(dir, job_id))
                    {
                        std::cerr << "Kaarne: build job " << job_id << " could not release gate lock " << kaarne::utf8_string(dir)
                                  << " (already gone, or owner.txt no longer names this job -- left untouched)" << std::endl;
                    }
                }
            }
        };

        // `config="release"` on configure/build.
        // The launcher reads the environment variable (kBuildConfigEnv, above); the job row records the
        // choice as a "config=<name>" entry of targets_json (no schema change),
        // which the startup reconcile reads back and strips from the ninja targets.
        inline constexpr std::string_view kBuildConfigTargetPrefix = "config=";

        [[nodiscard]] std::string build_config_from_targets(const std::vector<std::string>& targets)
        {
            for (const auto& target : targets)
            {
                if (target.starts_with(kBuildConfigTargetPrefix))
                {
                    return target.substr(kBuildConfigTargetPrefix.size());
                }
            }
            return {};
        }

        struct BuildJobSpawnContext
        {
            std::string job_id;
            std::filesystem::path working_dir;
            std::filesystem::path launcher_path;
            std::string action;
            std::vector<std::string> targets;
            std::string origin_kind;
            std::string origin_id;
            // set once, at the SAME moment the row is created (handle_
            // build_run_action) or recomputed identically from a
            // surviving row's own fields (reconcile_queued_build_jobs_
            // at_startup) -- carried through so run_build_job_in_
            // background can call BuildJobScheduler::release_slot for the
            // exact (class, key) its own try_start_or_enqueue/hand-off
            // occupied, without recomputing it (and risking it drifting
            // from whatever decided to run this job in the first place).
            Orchestrator::BuildJobClass job_class = Orchestrator::BuildJobClass::Build;
            std::string scheduler_key;

            // ----------------------------------------------------------------
            // Gate additions — carried forward from
            // handle_build_run_action's own already-resolved caller context/
            // BuildProfile so the background thread (which has no `deps` and
            // must never touch dispatch_mutex_) can both build a gate-driven
            // rerun child's own row AND compute the parent's own verdict
            // without re-resolving anything.
            // ----------------------------------------------------------------
            std::string session_id; // copied onto every rerun-child row too, same as its parent
            // The named build configuration
            // (BuildProfile::configurations) a configure/build job runs; ""
            // = the default one. Exported to the launcher as kBuildConfigEnv.
            std::string build_config;
            std::optional<std::int64_t> repo_id;
            std::string system; // kaarne::Build::to_string(profile.system)
            std::string head_sha;
            // "" = a real top-level job; a non-empty parent job_id marks
            // this AS a rerun child of that job — see BuildJobDraft's own
            // header comment (BuildJobStore.hpp). A rerun child's own ctx
            // NEVER carries `gate` (below) — see run_build_job_in_
            // background's own attempt_of check for why children never
            // recurse into their own verdict chain.
            std::string attempt_of;
            // When set, spawn EXACTLY this command line instead of the
            // ordinary `cmd.exe /c "<launcher> <action> <targets...>"`
            // dispatch — used by gate reruns (`<profile.test> -tc=<name>` or
            // the plain full-suite rerun), which run the resolved TEST
            // COMMAND directly rather than through kaarne-build.bat/.sh:
            // that launcher's own `:kaarne_do_test` label (Worktree.cpp's
            // generate_kaarne_build_bat/.sh) invokes `profile.test` verbatim
            // with no passthrough for extra test-binary arguments (unlike
            // `build`/`all`, whose KBLD_TARGETS only ever feeds the ninja
            // invocation).
            // "Through the same launcher" is
            // honored in spirit: this reuses the SAME job-spawning
            // machinery (AgentProcess::spawn, the ENV RULE, log/registry
            // lifecycle, the build_job row) every ordinary job goes
            // through, just without kaarne-build.bat's own mode dispatch in
            // the middle.
            std::optional<std::string> direct_command;
            // Only ever set on a TOP-LEVEL `test` job's own context — the
            // resolved gate policy this job's own verdict chain applies.
            std::optional<kaarne::Build::BuildProfileGate> gate;
            // profile.test, captured once at the top-level job's own spawn
            // time — the base command every rerun is built from.
            std::string resolved_test_command;
            // who gets this job's "started"/
            // "finished" line. Only ever consulted for a TOP-LEVEL job
            // (attempt_of empty); a gate rerun child never notifies — its
            // parent's own "finished" line (sent after the whole chain)
            // already covers it.
            BuildJobNotifyTarget notify;
            // resolved
            // once when the job is created/re-enqueued (resolve_gate_lock_
            // dir(), RootsConfig.hpp) and only meaningful when
            // build_job_takes_gate_lock(action, attempt_of). `gate_hold` is
            // set by run_build_job_in_background to its own local hold once
            // acquired, so run_gate_rerun_job can point owner.txt's pid= at
            // each rerun child too.
            std::filesystem::path gate_lock_dir;
            // The machine-wide gate dir whose
            // `.web-slots` sibling holds the web-test slots; resolved for every
            // action that can run node (webtest, test, all). Empty = no slot
            // (unit-test contexts); never used for the gate lock itself.
            std::filesystem::path web_slot_gate_dir;
            GateLockHold* gate_hold = nullptr;
            // This job's machine-wide gate
            // ticket, owned by run_build_job_in_background (a local that
            // outlives both the etiquette and the gate wait); null for every
            // job that never takes the gate.
            Orchestrator::GateTicketHold* gate_ticket = nullptr;
            // Only ever set on a `webtest` job:
            // the profile's webTest block, resolved once at spawn time.
            std::optional<kaarne::Build::BuildProfileWebTest> web_test;
            // The profile's own `env` map, applied over the inherited
            // environment of the web test child (and its `node --version`
            // probe) -- the one way a profile (or a test) steers PATH.
            std::vector<std::pair<std::string, std::string>> web_test_env;
            // `webtest scope="browser"`: run webTest.browser's
            // command instead of the unit command (advisory: never attests).
            WebTestScope web_scope;
            // `test scope="quick"|
            // "touched"`: run_scoped_test_job instead of the gate (never
            // attests scope=full). Full for every other job.
            TestScope::Kind test_scope = TestScope::Kind::Full;
            // A scoped job's explicit `base`
            // (the lane tip, a resolved 40-hex sha; "" = none): the diff base
            // of its touched set AND the base_sha of the scope='lane'
            // attestation it records when green. Empty = no attestation.
            std::string lane_base;
            // scope=cases: the doctest -tc pattern list
            // and the number of rounds (1..3) run_cases_test_job runs; empty /
            // 1 for every other job.
            std::string cases;
            int cases_repeat = 1;
            // Area scope: the area id of the area list and
            // the depth run_scoped_test_job runs; "" / Quick for every other job.
            std::string area_id;
            TestScope::AreaDepth area_depth = TestScope::AreaDepth::Quick;
            // The profile's desktopTest block on
            // a top-level `test`/`all` job: the conditional `desktop` phase
            // (cargo test of desktop/src-tauri), selected only by a changed
            // path under desktopTest.paths.
            std::optional<kaarne::Build::BuildProfileDesktopTest> desktop_test;
            // The launcher's `desktop`
            // mode: Target = this build job IS the desktop step (targets
            // ["desktop"]); AfterAll = the `all` chain ends with it.
            BuildDesktopStep desktop_step = BuildDesktopStep::None;
            // The test storage backend this job runs with
            // (BuildStorage::Selection; default sqlite). Every step of the job
            // -- web/desktop pre-phases, the suite, each gate phase and every
            // rerun child -- carries it unchanged (JobStepOptions::storage).
            BuildStorage::Selection storage;
        };

        // The storage selection a step of
        // `ctx` carries: every step of a configure/build/test (full, quick,
        // touched)/all job and of a gate rerun child. A webtest gets none:
        // its env stays bare and its log has no provenance line.
        [[nodiscard]] const BuildStorage::Selection* storage_for_step(const BuildJobSpawnContext& ctx)
        {
            const bool storage_action = ctx.action == "configure" || ctx.action == "build" || ctx.action == "test" || ctx.action == "all";
            return storage_action ? &ctx.storage : nullptr;
        }

        // The outcome of running ONE command line to completion as a
        // build_job row (top-level OR a gate-driven rerun child — see
        // run_job_to_completion's own header comment). `full_log_text` is
        // the WHOLE captured output, not just the bounded `tail` written
        // onto the row's own summary_json — the verdict parsing needs the
        // real thing (the doctest summary line/TEST CASE: failure headers
        // can sit well outside the last kBuildLogTailLines lines once a
        // suite has more than a couple of failures).
        // See run_job_to_completion's wait loop. The marker is the doctest
        // summary line's own prefix (the same line find_doctest_summary_in_
        // text / the gate profile's summaryRegex key on); the linger bound
        // defaults to 60 s and KAARNE_BUILD_SUMMARY_LINGER_MS (milliseconds,
        // > 0) overrides it -- the test seam, read once per job.
        constexpr std::string_view kDoctestSummaryMarker = "[doctest] test cases:";

        constexpr std::string_view kDoctestStatusMarker = "[doctest] Status:";

        // Which `[doctest] test cases:` line is the TOP-LEVEL test process's
        // own final summary, read one complete line at a time from ONE step's
        // output (one run_job_to_completion call = one process tree).
        //
        // Two shapes, never mixed within a step:
        //  - LEGACY (no case-progress plan seen): any summary line at column 0
        //    counts the moment it arrives -- the crash rule, kept
        //    byte-for-byte for a suite without tests/support/case_progress.hpp
        //    (and the stub launchers that model one). The column-0 anchor
        //    (gate) still keeps a mid-line/indented echo out.
        //  - STRUCTURED: the top-level kaarne_tests.exe prints doctest's prelude
        //    (`[doctest] doctest version is ...` / `[doctest] run with ...`) and
        //    then a `[n/total] <case>` line per case it starts. The first
        //    progress line after the prelude fixes the plan's `total` (ninja's
        //    own `[n/total]` lines in an `all` job come before the prelude and
        //    never count), and `top_n` follows that plan. A summary line counts
        //    only when (a) its case count N equals `top_n` -- doctest's own
        //    numTestCasesPassingFilters, i.e. the cases this process started,
        //    also when it crashed mid-run -- AND (b) a column-0 `[doctest]
        //    Status:` line follows within kStatusWindowLines lines (doctest's
        //    test_run_end prints test cases / assertions / Status together).
        //    A NESTED child's summary inside a test's own logged output (e.g. a
        //    red GATE-SLICES case dumping its
        //    stand-in suites' `3 | 3 passed`, `1 | 1 passed` and the nested
        //    daemon's combined `4 | 4 passed` mid-run) fails (a), and
        //    neither stand-ins nor the slice runner's combined line ever carry
        //    (b), so it neither starts the linger clock nor becomes the step's
        //    summary or doctestLines.
        class TopLevelDoctestSummaryTracker
        {
        public:
            void feed(std::string_view chunk)
            {
                std::size_t start = 0;
                for (std::size_t nl = chunk.find('\n'); nl != std::string_view::npos; nl = chunk.find('\n', start))
                {
                    partial_.append(chunk.substr(start, nl - start));
                    on_line(partial_);
                    partial_.clear();
                    start = nl + 1;
                }
                partial_.append(chunk.substr(start));
            }

            // The step is over: a last line without a trailing newline counts too.
            void finish()
            {
                if (!partial_.empty())
                {
                    on_line(partial_);
                    partial_.clear();
                }
            }

            // The linger watchdog's trigger: the top-level process printed its
            // own final summary (first time only matters to the caller).
            [[nodiscard]] bool final_summary_seen() const { return !block_.empty(); }
            [[nodiscard]] bool structured() const { return plan_total_ > 0; }
            // STRUCTURED: the top-level's own last confirmed block (its `test
            // cases:` line and its `Status:` line). LEGACY: every line with the
            // summary or Status marker anywhere (the earlier doctestLines
            // filter, unchanged).
            [[nodiscard]] std::vector<std::string> doctest_lines() const { return structured() ? block_ : legacy_lines_; }

        private:
            static constexpr int kStatusWindowLines = 3;

            [[nodiscard]] static std::optional<unsigned long long> leading_number(std::string_view text)
            {
                std::size_t i = 0;
                while (i < text.size() && text[i] == ' ')
                {
                    ++i;
                }
                const std::size_t digits_start = i;
                unsigned long long value = 0;
                while (i < text.size() && std::isdigit(static_cast<unsigned char>(text[i])) != 0 && i - digits_start < 12)
                {
                    value = value * 10 + static_cast<unsigned long long>(text[i] - '0');
                    ++i;
                }
                if (i == digits_start)
                {
                    return std::nullopt;
                }
                return value;
            }

            // `[n/total] ...` at column 0 -> (n, total).
            [[nodiscard]] static std::optional<std::pair<unsigned long long, unsigned long long>> progress_of(std::string_view line)
            {
                if (line.size() < 5 || line[0] != '[')
                {
                    return std::nullopt;
                }
                const auto slash = line.find('/');
                const auto close = line.find(']');
                if (slash == std::string_view::npos || close == std::string_view::npos || slash > close || close + 1 >= line.size() ||
                    line[close + 1] != ' ')
                {
                    return std::nullopt;
                }
                const std::string_view n_text = line.substr(1, slash - 1);
                const std::string_view total_text = line.substr(slash + 1, close - slash - 1);
                const auto all_digits = [](std::string_view s) {
                    return !s.empty() && s.size() <= 12 && std::all_of(s.begin(), s.end(), [](char c) { return std::isdigit(static_cast<unsigned char>(c)) != 0; });
                };
                if (!all_digits(n_text) || !all_digits(total_text))
                {
                    return std::nullopt;
                }
                return std::make_pair(*leading_number(n_text), *leading_number(total_text));
            }

            void on_line(std::string line)
            {
                while (!line.empty() && line.back() == '\r')
                {
                    line.pop_back();
                }
                const std::string_view view(line);
                if (view.find(kDoctestSummaryMarker) != std::string_view::npos || view.find(kDoctestStatusMarker) != std::string_view::npos)
                {
                    legacy_lines_.push_back(line);
                }
                const bool is_summary = view.starts_with(kDoctestSummaryMarker);
                if (candidate_)
                {
                    if (view.starts_with(kDoctestStatusMarker))
                    {
                        block_ = {*candidate_, line};
                        candidate_.reset();
                        return;
                    }
                    if (is_summary || --candidate_window_ <= 0)
                    {
                        candidate_.reset();
                    }
                }
                if (plan_total_ == 0)
                {
                    if (view.starts_with("[doctest] doctest version is") || view.starts_with("[doctest] run with"))
                    {
                        prelude_seen_ = true;
                    }
                    else if (prelude_seen_)
                    {
                        if (const auto progress = progress_of(view); progress && progress->second > 0)
                        {
                            plan_total_ = progress->second;
                            top_n_ = progress->first;
                            // Anything summary-shaped before the plan was not this process's own final summary.
                            block_.clear();
                        }
                    }
                }
                else if (const auto progress = progress_of(view); progress && progress->second == plan_total_ && progress->first > top_n_)
                {
                    top_n_ = progress->first;
                }
                if (!is_summary)
                {
                    return;
                }
                if (plan_total_ == 0)
                {
                    // LEGACY: the column-0 summary itself.
                    block_ = {line};
                    return;
                }
                if (const auto cases = leading_number(view.substr(kDoctestSummaryMarker.size())); cases && *cases == top_n_)
                {
                    candidate_ = line;
                    candidate_window_ = kStatusWindowLines;
                }
            }

            std::string partial_;
            bool prelude_seen_ = false;
            unsigned long long plan_total_ = 0;
            unsigned long long top_n_ = 0;
            std::optional<std::string> candidate_;
            int candidate_window_ = 0;
            std::vector<std::string> block_;
            std::vector<std::string> legacy_lines_;
        };

        [[nodiscard]] std::chrono::milliseconds build_job_summary_linger()
        {
            constexpr std::chrono::milliseconds kDefault{60000};
            const auto raw = kaarne::brand_env("BUILD_SUMMARY_LINGER_MS");
            if (!raw || raw->empty())
            {
                return kDefault;
            }
            char* end = nullptr;
            const long long value = std::strtoll(raw->c_str(), &end, 10);
            if (end == raw->c_str() || *end != '\0' || value <= 0)
            {
                return kDefault;
            }
            return std::chrono::milliseconds(value);
        }

        struct RunToCompletionResult
        {
            std::string job_id;
            std::string status; // succeeded | failed | cancelled
            int exit_code = -1;
            // The step's tree commit
            // record (job_memory_summary_json; {"supported": false} when the
            // step never spawned) and, when a memory limit was hit, the
            // summary.memoryLimit object (null otherwise).
            nlohmann::json memory = nlohmann::json{{"supported", false}};
            nlohmann::json memory_limit_hit = nullptr;
            std::string full_log_text;
            std::string log_path;
            // The Entry::cancel_reason of a cancelled run
            // ("" = none / not cancelled).
            std::string cancel_reason;
            // What a
            // multi-step caller needs to write the row itself: the bounded
            // tail and summary.reason this step would have written.
            std::vector<std::string> tail;
            std::string reason;
            // What the step's
            // TopLevelDoctestSummaryTracker saw: `summary_structured` = a
            // case-progress plan was printed (so only the top-level block
            // counts); `top_level_summary_lines` = that block (empty = the
            // top-level process never printed its own summary); and the
            // step's doctestLines (see TopLevelDoctestSummaryTracker::
            // doctest_lines).
            bool summary_structured = false;
            std::vector<std::string> top_level_summary_lines;
            std::vector<std::string> doctest_lines;
        };

        // One step of a PHASED job (several processes, one
        // build_job row, one log). Null = the ordinary single-process job,
        // byte-identical to before.
        struct JobStepOptions
        {
            // The job-wide multi-step registration (BuildJobRegistry::
            // register_multi_step_job): this step attaches its process to it
            // instead of registering its own.
            std::shared_ptr<Orchestrator::BuildJobRegistry::Entry> job_entry;
            // true: the row is still 'queued' -> start_build_job_running.
            // false: the row is 'running' from an earlier step ->
            // set_build_job_running_process (never resurrects a closed row).
            bool first_step = true;
            // false: leave the row 'running' -- the caller finishes it once.
            bool finish_row = true;
            // Append to the job's log instead of truncating it.
            bool append_log = false;
            // Layered on top of the ENV RULE environment (KAARNE_TEST_ARGS).
            std::vector<std::pair<std::string, std::string>> extra_env;
            // Written to the log (and the captured text) before the spawn.
            std::string banner;
            // webtest: no ENV RULE scratch roots at all -- only the
            // removals below; the child inherits everything else (PATH above
            // all) untouched.
            bool bare_env = false;
            // The names bare_env strips (empty = the three daemon-identity names).
            std::vector<std::string> bare_env_removals;
            // > 0: past this many seconds the job's own process tree is killed
            // through the live-handle cancel tier and the job ends failed with
            // summary.reason="timeout" (the linger-kill shape).
            int timeout_sec = 0;
            // non-null = the job
            // thread samples its child's recorded process tree every
            // browser_footprint_sample_interval() into this (the browser-scope
            // webtest only; every other step leaves it null and samples nothing).
            BrowserFootprint* footprint = nullptr;
            // The job's storage selection (BuildStorage):
            // non-null = this step's ENV RULE environment carries its
            // KAARNE_TEST_STORAGE/KAARNE_PG_ROOT; when it records_provenance()
            // (a debug override was active), a step that OPENS the log (append_log
            // false) also writes BuildStorage::provenance_log_line() as its
            // first line, and a step that finishes the row adds
            // summary.storage. Null = the default sqlite environment, no
            // provenance line (a scoped test job, a plain webtest).
            const BuildStorage::Selection* storage = nullptr;
        };

        // The sampler seam (set_browser_footprint_sampler_for_test).
        std::mutex& browser_footprint_sampler_mutex()
        {
            static std::mutex mutex;
            return mutex;
        }

        std::function<std::vector<Orchestrator::TrackedProcess>()>& browser_footprint_sampler_override()
        {
            static std::function<std::vector<Orchestrator::TrackedProcess>()> sampler;
            return sampler;
        }

        std::atomic<long long> browser_footprint_interval_ms_for_test{0};

        // One footprint sample of `process`'s recorded tree: its Job Object's
        // live members (AgentProcess::job_members -- this object's own job
        // mutex only, no dispatch_mutex_, no registry), or the test sampler.
        void sample_browser_footprint(BrowserFootprint& footprint, Orchestrator::AgentProcess& process)
        {
            std::function<std::vector<Orchestrator::TrackedProcess>()> sampler;
            {
                std::lock_guard<std::mutex> lock(browser_footprint_sampler_mutex());
                sampler = browser_footprint_sampler_override();
            }
            record_browser_footprint_sample(footprint, sampler ? sampler() : process.job_members());
        }

        // ------------------------------------------------------------------
        // The CANARY. Four files a live gate run must
        // never see change out from under it mid-build: the two generated
        // launchers and the preset a stale worktree could silently pick up
        // a DIFFERENT one of mid-run (CMakeUserPresets.json, kaarne-build.
        // bat/.sh -- Worktree.cpp's own write_build_launchers/
        // write_cmake_user_presets, always written at the working_dir's own
        // root), plus the ONE shared sccache binary every worktree's
        // generated preset points at by absolute path
        // (`<cache_root>/bin/sccache.exe` -- Worktree.cpp's own
        // resolve_sccache_executable/write_cmake_user_presets comment on
        // why this exact path, never PATH-searched). A top-level job
        // records each file's (existence, mtime, sha256) right before its
        // subprocess spawns, then again once it exits -- ANY difference
        // means one of these four files was rewritten (a concurrent
        // `--set-cache-backend`, a worktree re-provision, a manual edit)
        // WHILE this job's own build/test run was using it, which makes
        // the run's own result unsafe to trust regardless of its own exit
        // code.
        // ------------------------------------------------------------------

        struct CanaryFileState
        {
            std::string path; // utf8, absolute -- also the mismatch message's own "<file>"
            bool existed = false;
            long long mtime_ticks = 0; // std::filesystem::file_time_type's own raw tick count -- compared for equality only, never formatted
            std::string sha256;        // "" when `existed` is false or the file could not be read
        };

        // The four canary paths for one job's own working_dir -- three
        // relative to it (CMakeUserPresets.json, kaarne-build.bat/.sh, all
        // written at the worktree root regardless of host OS -- both
        // launchers exist side by side on every platform, see Worktree.cpp's
        // write_build_launchers), one machine-wide
        // (`<cache_root>/bin/sccache.exe`, Orchestrator::cache_root() --
        // the SAME root every worktree's own generated preset/launcher
        // bakes in as an absolute path, never re-derived from a job's own
        // working_dir). Always exactly these four, always in this order --
        // compare_canary_snapshots below relies on two snapshots captured
        // via this same function lining up index-for-index.
        [[nodiscard]] std::vector<std::filesystem::path> canary_file_paths(const std::filesystem::path& working_dir)
        {
            return {
                working_dir / "CMakeUserPresets.json",
                working_dir / "kaarne-build.bat",
                working_dir / "kaarne-build.sh",
                Orchestrator::cache_root() / "bin" / "sccache.exe",
            };
        }

        [[nodiscard]] std::string sha256_of_file(const std::filesystem::path& path)
        {
            std::ifstream in(path, std::ios::binary);
            if (!in.is_open())
            {
                return {};
            }
            std::ostringstream buffer;
            buffer << in.rdbuf();
            return kaarne::sha256_hex(buffer.str());
        }

        [[nodiscard]] CanaryFileState capture_canary_file_state(const std::filesystem::path& path)
        {
            CanaryFileState state;
            state.path = kaarne::utf8_string(path);
            std::error_code ec;
            if (!std::filesystem::exists(path, ec) || ec)
            {
                return state; // existed=false, sha256="" -- an absent canary file is itself part of its own recorded state
            }
            state.existed = true;
            if (const auto mtime = std::filesystem::last_write_time(path, ec); !ec)
            {
                state.mtime_ticks = mtime.time_since_epoch().count();
            }
            state.sha256 = sha256_of_file(path);
            return state;
        }

        [[nodiscard]] std::vector<CanaryFileState> capture_canary_snapshot(const std::filesystem::path& working_dir)
        {
            std::vector<CanaryFileState> out;
            for (const auto& path : canary_file_paths(working_dir))
            {
                out.push_back(capture_canary_file_state(path));
            }
            return out;
        }

        [[nodiscard]] nlohmann::json canary_snapshot_to_json(const std::vector<CanaryFileState>& snapshot)
        {
            nlohmann::json files = nlohmann::json::array();
            for (const auto& file : snapshot)
            {
                files.push_back(
                    {{"path", file.path}, {"existed", file.existed}, {"mtimeTicks", file.mtime_ticks}, {"sha256", file.sha256}});
            }
            return nlohmann::json{{"files", files}};
        }

        // nullopt = every file identical (existed/mtime/sha256, index for
        // index); otherwise the FIRST mismatching file's own recorded path
        // -- the task's own "reason=canary, names which file changed"
        // wording is singular, and the first divergence found is already
        // sufficient evidence something touched this job's own canary set.
        [[nodiscard]] std::optional<std::string> compare_canary_snapshots(
            const std::vector<CanaryFileState>& baseline, const std::vector<CanaryFileState>& after)
        {
            for (std::size_t i = 0; i < baseline.size() && i < after.size(); ++i)
            {
                if (baseline[i].existed != after[i].existed || baseline[i].mtime_ticks != after[i].mtime_ticks ||
                    baseline[i].sha256 != after[i].sha256)
                {
                    return baseline[i].path;
                }
            }
            return std::nullopt;
        }

        // What a job took from its
        // start: the canary baseline, and a line for its log when the launcher
        // pair was regenerated or was stale and left alone.
        struct JobStartCanary
        {
            std::vector<CanaryFileState> baseline;
            std::string launcher_note;

            // The note goes AFTER the banner: a scoped job's first log line
            // must stay its GATE-SLICES banner (find_gate_filter_option).
            [[nodiscard]] std::string take_banner_with_note(const std::string& banner)
            {
                return launcher_note.empty() ? banner : banner + "\n" + std::exchange(launcher_note, std::string());
            }

            void add_note(const std::string& line)
            {
                if (!line.empty())
                {
                    launcher_note = launcher_note.empty() ? line : launcher_note + "\n" + line;
                }
            }
        };

        // The job a regeneration in `working_dir` would disturb, or nullopt:
        // any other row there that is running (a rerun child records no
        // baseline) or queued with a recorded baseline (about to spawn). The
        // row is the lease: it clears at finish_build_job, before a caller's
        // `wait` can return. A webtest never runs a launcher.
        [[nodiscard]] std::optional<std::string> launcher_user_in_worktree(
            Storage::WriteQueue* write_queue, const std::string& job_id, const std::filesystem::path& working_dir)
        {
            const auto in_this_worktree = [&](const Storage::BuildJobRow& row) {
                std::error_code ec;
                return row.job_id != job_id && row.action != "webtest" &&
                    std::filesystem::equivalent(kaarne::path_from_utf8(row.working_dir), working_dir, ec) && !ec;
            };
            const auto running = write_queue->submit([](Storage::Database& db) { return Storage::list_running_build_jobs(db); }).get();
            const auto queued = write_queue->submit([](Storage::Database& db) { return Storage::list_queued_build_jobs(db); }).get();
            if (!running || !queued)
            {
                return std::string("(unknown, the build_job read failed)"); // doubt leaves the launchers alone
            }
            for (const auto& row : *running)
            {
                if (in_this_worktree(row))
                {
                    return row.job_id;
                }
            }
            for (const auto& row : *queued)
            {
                if (!row.canary_baseline_json.empty() && in_this_worktree(row))
                {
                    return row.job_id;
                }
            }
            return std::nullopt;
        }

        // The launcher pair is regenerated here and nowhere later: right
        // before the baseline, so the canary compares a running job against
        // the launcher it started with, and a change during the run still
        // fails it. The mutex makes check + regenerate + baseline one step
        // against every other job start in this process: a concurrent start
        // either sees this job's recorded baseline or finished regenerating
        // first. This is its only acquirer, always on a job thread (no
        // dispatch lock held); the writer thread never takes it, so the
        // WriteQueue waits below cannot deadlock on it.
        [[nodiscard]] JobStartCanary begin_job_canary(
            Storage::WriteQueue* write_queue, const std::string& job_id, const std::filesystem::path& working_dir)
        {
            static std::mutex start_mutex;
            const std::lock_guard<std::mutex> lock(start_mutex);

            JobStartCanary out;

            // PRESET PROFILE FLIP -- the job start also
            // brings CMakeUserPresets.json up to what this build writes (one
            // preset family, the new one), not only a launch, resume or interrupt-respawn
            // does: a worktree whose presets hold only the old family, rebased
            // onto a build.json that names `kaarne-central-build`, would
            // otherwise configure into "no such preset". Same rules as the
            // launcher pair below: only in a Kaarne-provisioned linked worktree
            // (refresh_worktree_presets checks that again itself; the primary
            // checkout is never touched), only for a job with an owning session,
            // and never while another job there holds its own canary baseline
            // (the presets file is one of the four canary files). Before the
            // baseline, so this job's own canary never sees it. A failure is a
            // log line and the job carries on, as at the launch call sites.
            // Lock order: start_mutex, then refresh_worktree_presets' own
            // process-wide mutex (no caller of that one takes start_mutex).
            if (Orchestrator::is_kaarne_provisioned_linked_worktree(working_dir))
            {
                const auto own_row = write_queue->submit([&](Storage::Database& db) { return Storage::get_build_job(db, job_id); }).get();
                if (!own_row || !own_row->has_value() || (*own_row)->session_id.empty())
                {
                    // A bare operator's job names a path, not an owner: left as it is, silently (no change from before).
                }
                else if (const auto user = launcher_user_in_worktree(write_queue, job_id, working_dir))
                {
                    out.add_note("Kaarne: PRESETS-REFRESH CMakeUserPresets.json NOT checked: job " + *user +
                        " is using this worktree (a rewrite would fail its canary)");
                }
                else if (const auto refreshed = Orchestrator::refresh_worktree_presets(working_dir, working_dir); !refreshed)
                {
                    out.add_note("Kaarne: PRESETS-REFRESH " + refreshed.error().message);
                }
                else if (*refreshed)
                {
                    out.add_note("Kaarne: PRESETS-REFRESH CMakeUserPresets.json regenerated before this job");
                }
            }

            const auto check = Orchestrator::check_worktree_launcher_profile(working_dir);
            if (check.state == Orchestrator::LauncherProfileCheck::State::ProfileInvalid)
            {
                out.add_note("Kaarne: LAUNCHER-REFRESH .kaarne/build.json changed but does not parse -- kaarne-build.bat/.sh left as they are");
            }
            else if (check.state == Orchestrator::LauncherProfileCheck::State::Stale)
            {
                const auto short_sha = [](const std::string& sha) { return sha.empty() ? std::string("none") : sha.substr(0, 12); };
                const std::string stale = "kaarne-build.bat/.sh record profile " + short_sha(check.recorded) + ", .kaarne/build.json is " + short_sha(check.current);
                // Only a job with an owning session: its working dir is that
                // session's own worktree (the handler never reads `workingDir`
                // for one). A bare operator's job names a path, not an owner.
                const auto own_row = write_queue->submit([&](Storage::Database& db) { return Storage::get_build_job(db, job_id); }).get();
                if (!own_row || !own_row->has_value() || (*own_row)->session_id.empty())
                {
                    out.add_note("Kaarne: LAUNCHER-REFRESH " + stale + " -- NOT regenerated: this job has no owning session");
                }
                else if (const auto user = launcher_user_in_worktree(write_queue, job_id, working_dir))
                {
                    out.add_note("Kaarne: LAUNCHER-REFRESH " + stale + " -- NOT regenerated: job " + *user +
                        " is using this worktree (a rewrite would fail its canary). This job runs the old launcher; run it again after that job ends");
                }
                else if (const auto written = Orchestrator::write_worktree_build_launchers(working_dir, /*check_only=*/false); !written)
                {
                    out.add_note("Kaarne: LAUNCHER-REFRESH " + stale + " -- regeneration FAILED: " + written.error().message);
                }
                else
                {
                    out.add_note("Kaarne: LAUNCHER-REFRESH " + stale + " -- regenerated both before this job");
                }
            }

            out.baseline = capture_canary_snapshot(working_dir);
            const std::string baseline_json = canary_snapshot_to_json(out.baseline).dump();
            (void)write_queue->submit([&](Storage::Database& db) { return Storage::set_build_job_canary_baseline(db, job_id, baseline_json); }).get();
            return out;
        }

        // Spawns `command` in `working_dir` under the standard ENV
        // RULE environment, writes output to a fresh
        // `<job_id>.log`, registers with BuildJobRegistry for cancel
        // reachability, blocks THIS THREAD until the process exits, and
        // writes start_build_job_running/finish_build_job on `job_id`'s
        // own row — `job_id`'s row must already exist ('queued') before
        // this is called. Shared by the top-level job entry point
        // (run_build_job_in_background, whose row/slot come from
        // BuildJobScheduler's own hand-off) and by the gate-driven rerun
        // children (run_gate_rerun_job, whose row is created directly by
        // the verdict state machine, with NO scheduler involvement at all
        // — see run_gate_rerun_job's own header comment for why a rerun
        // must never request or release a scheduler slot of its own).
        // NEVER touches dispatch_mutex_ and NEVER touches
        // BuildJobScheduler — both are strictly the CALLER's own
        // responsibility, so this one function can serve both shapes.
        //
        // `on_started` — called once, on THIS job
        // thread, right after the row's 'running' transition is durably
        // written and the live handle is registered for cancel (so a
        // notification's delivery time never delays cancel reachability),
        // with the job's own log path. Empty for rerun children.
        //
        // `gate_hold` -- the machine-wide gate
        // lock this run happens under, if any (never owned here): owner.txt's
        // pid= is pointed at the spawned child right after spawn (before the
        // row even goes 'running') and back at this hosting process the
        // moment the wait loop observes the child's exit.
        [[nodiscard]] RunToCompletionResult run_job_to_completion(
            Storage::WriteQueue* write_queue, const std::string& job_id, const std::filesystem::path& working_dir,
            Platform::CommandSpec command, const std::string& action,
            const std::function<void(const std::string& log_path)>& on_started = {}, const GateLockHold* gate_hold = nullptr,
            bool check_canary = false, const JobStepOptions* step = nullptr)
        {
            RunToCompletionResult result;
            result.job_id = job_id;
            // The ended-process ledger's position at job start: a compile of this
            // worktree that a session drain ends while this job runs is named in its summary (below).
            const std::uint64_t drain_ledger_mark = Orchestrator::ended_process_ledger_mark();
            const bool first_step = step == nullptr || step->first_step;
            const bool finish_row = step == nullptr || step->finish_row;

            // The canary baseline, captured before ANYTHING else in this
            // function (job_env creation, spawn) so it genuinely reflects
            // "at job start", and recorded on the row right away (never
            // held only in memory) so a caller polling `status` mid-run can
            // already see it. `check_canary` is false for every gate rerun
            // child (run_gate_rerun_job never passes true) -- a rerun
            // shares its parent's already-recorded baseline conceptually,
            // and re-checking per rerun would just add noise for the same
            // four files a fast, sequential rerun chain has no real chance
            // to see mutated between one rerun and the next.
            std::vector<CanaryFileState> canary_baseline;
            std::string launcher_note;
            if (check_canary)
            {
                JobStartCanary job_start = begin_job_canary(write_queue, job_id, working_dir);
                canary_baseline = std::move(job_start.baseline);
                launcher_note = std::move(job_start.launcher_note);
            }

            // ENV RULE — scratch dirs are created here, before
            // spawn, and removed unconditionally on every exit path below
            // (spawn failure included — nothing was ever run against them,
            // but they were still created). `action`
            // decides whether KAARNE_PROJECT_ROOT gets redirected
            // under the scratch tree — see build_job_environment's own
            // header comment.
            BuildJobEnvironment job_env;
            if (step != nullptr && step->bare_env)
            {
                job_env.removals = step->bare_env_removals.empty()
                    ? std::vector<std::string>{"KAARNE_DAEMON_URL", "KAARNE_DAEMON_TOKEN", "KAARNE_AGENT_SESSION_ID"}
                    : step->bare_env_removals;
            }
            else
            {
                job_env = build_job_environment(
                    job_id, working_dir, action, step != nullptr && step->storage != nullptr ? *step->storage : BuildStorage::Selection{});
            }
            if (step != nullptr)
            {
                for (const auto& [name, value] : step->extra_env)
                {
                    job_env.overrides.emplace_back(name, value);
                    // The spawn applies removals AFTER overrides, so a step that sets a name the
                    // ENV RULE strips by default (KAARNE_BUILD_CONFIG) must lift
                    // that removal, or its value would never reach the child.
                    std::erase_if(job_env.removals, [&](const std::string& removed) { return removed == name; });
                }
            }
            auto scratch_cleanup = [&job_env](const std::vector<std::filesystem::path>& keep_dirs = {}) {
                if (job_env.scratch_root.empty())
                {
                    return; // bare_env: nothing was created
                }
                BuildStorage::remove_scratch_tree(job_env.scratch_root, keep_dirs); // keeps a PG cluster dir that could not be proven gone
            };

            // The job's cwd and ENV RULE environment
            // ride on the CommandSpec; AgentProcess::spawn(spec) renders it
            // once and calls the same string spawn with exactly these values
            // (separate_stderr stays false: one combined log).
            command.cwd = working_dir;
            command.env_overrides = job_env.overrides;
            command.env_removals = job_env.removals;
            auto process = Orchestrator::AgentProcess::spawn(command, /*session_id_for_log=*/job_id,
                /*supports_control_request_interrupt=*/false);
            if (!process)
            {
                nlohmann::json summary{{"tail", nlohmann::json::array({"spawn failed: " + process.error().message})}};
                // A memory-limited step whose limit could not be
                // set started nothing (fail-closed); the reason says so.
                if (command.memory_limit.any() && process.error().message.find(Orchestrator::kMemoryLimitUnavailableMarker) != std::string::npos)
                {
                    summary["reason"] = "memory-limit-unavailable";
                    result.reason = "memory-limit-unavailable";
                }
                if (finish_row)
                {
                    (void)write_queue->submit([&](Storage::Database& db) { return Storage::finish_build_job(db, job_id, "failed", std::nullopt, row_summary_dump(summary)); })
                        .get();
                }
                scratch_cleanup();
                result.status = "failed";
                result.full_log_text = "spawn failed: " + process.error().message;
                result.tail = {result.full_log_text};
                return result;
            }

            const std::filesystem::path log_dir = build_job_log_dir(working_dir);
            std::error_code dir_ec;
            std::filesystem::create_directories(log_dir, dir_ec);
            // The per-worktree job log folder --
            // kind job-logs, owned by the job's working dir. Idempotent (every
            // job of this worktree passes here; an existing valid manifest is
            // kept) and best-effort: a failure is only logged.
            if (!dir_ec)
            {
                (void)Orchestrator::record_dir_manifest(log_dir,
                    Orchestrator::DirManifestSpec{.kind = Orchestrator::DirKind::JobLogs,
                        .made_by = Orchestrator::DirMadeBy::Daemon,
                        .owner_working_dir = working_dir,
                        .repo = kaarne::utf8_string(log_dir.parent_path().filename()),
                        .label = kaarne::utf8_string(log_dir.filename())},
                    "build_job_log_dir");
            }
            const std::filesystem::path log_path = log_dir / (job_id + ".log");
            const bool append_log = step != nullptr && step->append_log;
            std::ofstream log_file(log_path, (append_log ? std::ios::app : std::ios::trunc) | std::ios::binary);
            const std::string log_path_str = log_file.is_open() ? kaarne::utf8_string(log_path) : std::string{};
            result.log_path = log_path_str;

            const std::optional<long long> pid = (*process)->pid();
            if (gate_hold != nullptr && pid.has_value())
            {
                gate_hold->set_owner_pid(*pid);
            }
            // The REAL running image, not a
            // placeholder script path; see query_running_process_image_
            // path's own header comment above for why this is what makes
            // the pid-reuse guard downstream (BuildJobStore.cpp's
            // stop_build_job_by_pid, and reconcile_build_jobs_at_startup)
            // meaningful at all.
            const std::string image_path = pid.has_value() ? query_running_process_image_path(*pid) : std::string{};
            bool row_still_open = true;
            if (first_step)
            {
                // Only a still-'queued' row starts. Refused = a
                // canceller closed it while we spawned: the same path as a
                // closed row between steps below (kill our own child, cancelled).
                auto started = write_queue
                                   ->submit([&](Storage::Database& db) {
                                       return Storage::start_build_job_running(
                                           db, job_id, pid.has_value() ? std::optional<std::int64_t>(*pid) : std::nullopt, image_path, log_path_str);
                                   })
                                   .get();
                row_still_open = !started.has_value() || *started;
            }
            else
            {
                // A later step of a phased job: re-point the
                // row at THIS child, and only while nobody closed the row.
                auto updated = write_queue
                                   ->submit([&](Storage::Database& db) {
                                       return Storage::set_build_job_running_process(
                                           db, job_id, pid.has_value() ? std::optional<std::int64_t>(*pid) : std::nullopt, image_path);
                                   })
                                   .get();
                row_still_open = !updated.has_value() || *updated;
            }

            // The live-handle half of this task's
            // two-tier cancel discipline (BuildJobRegistry.hpp's own
            // header comment). Registered AFTER start_build_job_running
            // above lands, unregistered unconditionally on every exit path
            // below via RAII. A phased job's step attaches to
            // the job-wide registration instead (and detaches, never
            // unregisters -- the job owns that).
            std::shared_ptr<Orchestrator::BuildJobRegistry::Entry> registry_entry;
            bool attached = true;
            if (step != nullptr && step->job_entry)
            {
                registry_entry = step->job_entry;
                attached = Orchestrator::BuildJobRegistry::attach_process(registry_entry, (*process).get());
            }
            else
            {
                registry_entry = Orchestrator::BuildJobRegistry::instance().register_job(job_id, (*process).get());
            }
            struct RegistryGuard
            {
                std::string job_id;
                std::shared_ptr<Orchestrator::BuildJobRegistry::Entry> entry;
                bool detach_only;
                ~RegistryGuard()
                {
                    if (detach_only)
                    {
                        Orchestrator::BuildJobRegistry::detach_process(entry);
                    }
                    else
                    {
                        Orchestrator::BuildJobRegistry::instance().unregister_job(job_id, entry);
                    }
                }
            } registry_guard{job_id, registry_entry, step != nullptr && step->job_entry != nullptr};
            if (!attached || !row_still_open)
            {
                // A cancel landed between this job's steps (in this process:
                // the flag; from another: the row closed). This step must not
                // run: kill our own just-spawned child by its handle.
                (*process)->kill();
                (void)(*process)->wait(5000);
                if (!row_still_open && !registry_entry->cancel_requested.load())
                {
                    registry_entry->cancel_requested.store(true);
                }
            }

            if (on_started)
            {
                on_started(log_path_str);
            }

            std::deque<std::string> tail;
            std::string pending;
            std::string full_text;
            // The step that OPENS the job's log names the
            // backend the job config chose, as the log's first line (kept out
            // of the bounded tail: it is provenance, not output).
            if (step != nullptr && step->storage != nullptr && !append_log && BuildStorage::records_provenance(*step->storage))
            {
                const std::string line = BuildStorage::provenance_log_line(*step->storage) + "\n";
                if (log_file.is_open())
                {
                    log_file << line;
                    log_file.flush();
                }
                full_text += line;
            }
            if (gate_hold != nullptr && !gate_hold->log_note.empty())
            {
                const std::string note = "Kaarne: build job " + job_id + " took the gate lock after: " + gate_hold->log_note + "\n";
                gate_hold->log_note.clear();
                if (log_file.is_open())
                {
                    log_file << note;
                    log_file.flush();
                }
                append_output_to_tail(tail, pending, note);
                full_text += note;
            }
            if (!launcher_note.empty())
            {
                const std::string note = launcher_note + "\n";
                if (log_file.is_open())
                {
                    log_file << note;
                    log_file.flush();
                }
                append_output_to_tail(tail, pending, note);
                full_text += note;
            }
            if (step != nullptr && !step->banner.empty())
            {
                const std::string banner = step->banner + "\n";
                if (log_file.is_open())
                {
                    log_file << banner;
                    log_file.flush();
                }
                append_output_to_tail(tail, pending, banner);
                full_text += banner;
            }
            int exit_code = -1;
            // A test binary that has printed its final `[doctest] test
            // cases:` summary has nothing left to do but exit. One that is
            // still alive build_job_summary_linger() later is a crashed/hung
            // exit (a test binary that prints its crash
            // summary and then lingers would hold the machine-wide gate
            // lock). The job kills it through the SAME live-handle tier
            // action="cancel" uses (BuildJobRegistry::cancel_if_present --
            // the recorded pid's tree, never a name), and finishes 'failed'
            // with summary.reason="crashed", which releases the gate lock
            // on the normal return path below.
            // Both linger bounds below read Orchestrator::
            // Clock::now() (ClockSeam.hpp) -- steady_clock::now() itself
            // unless a test installed a FakeClock, so a logic test drives the
            // bound in fake time. The 500 ms process wait stays real.
            const auto summary_linger = build_job_summary_linger();
            std::optional<Orchestrator::Clock::TimePoint> summary_seen_at;
            // Only the top-level process's own final summary
            // starts the clock, never a nested child's (see the tracker).
            TopLevelDoctestSummaryTracker summary_tracker;
            bool linger_killed = false;
            // The same linger bound, second shape:
            // the TEST CHILD is gone but the wrapper (this job's recorded
            // root, cmd.exe running kaarne-build.bat) is still alive. Its
            // children are tracked through the root's own Job Object
            // (AgentProcess::job_members -- live members only, pid-proven);
            // once a member whose image is gate_lock_test_image_name() has
            // been seen and NONE is alive for longer than the bound while the
            // root still runs, the root's tree is killed through the same
            // live-handle tier as the summary linger above, and the job ends
            // failed with reason=test-child-gone ("wrapper itself gone" is
            // simply the process exiting, handled by the wait below). Only
            // test|all runs, and never when the root IS the test image (a
            // gate rerun running the test binary directly: its own
            // self-spawned test-image stand-ins come and go while it lives).
            std::string linger_reason;
            const std::string test_child_image = lowercase_ascii(Orchestrator::gate_lock_test_image_name()); // for the log line
            const std::string test_child_key = Orchestrator::image_rule_key(Orchestrator::gate_lock_test_image_name());
            const bool watch_test_child = (action == "test" || action == "all") && pid.has_value() && !image_path.empty() &&
                Orchestrator::image_rule_key(image_path) != test_child_key;
            bool test_child_seen = false;
            std::optional<Orchestrator::Clock::TimePoint> test_child_gone_at;
            auto next_test_child_check = Orchestrator::Clock::now();
            const auto job_started_at = Orchestrator::Clock::now();
            BrowserFootprint* const footprint = step != nullptr ? step->footprint : nullptr;
            auto next_footprint_sample = Orchestrator::Clock::now();
            // A memory-limited step
            // (only the web test steps ask for one) checks its job's limit
            // messages on every 500 ms turn: the first hit kills the tree by
            // recorded pid (the timeout's own tier) and the job fails with
            // reason=memory-limit. The OS already refused the allocation at the
            // limit; the kill ends the process that would keep retrying it.
            const bool watch_memory_limit = command.memory_limit.any();
            nlohmann::json memory_limit_hit = nullptr;
            const auto record_memory_limit_hit = [&](const Orchestrator::JobMemoryUsage& usage, bool still_running) {
                std::string image;
                const long long hit_pid = usage.hits.front().pid;
                for (const auto& member : (*process)->job_members())
                {
                    if (member.pid == hit_pid)
                    {
                        image = std::filesystem::path(member.image).filename().string();
                        break;
                    }
                }
                memory_limit_hit = memory_limit_hit_json(usage, image);
                const bool job_hit = usage.hits.front().kind == Orchestrator::MemoryLimitHit::Kind::job;
                const std::string line = "Kaarne: build job " + job_id + ": MEMORY LIMIT -- process " + std::to_string(hit_pid) +
                    (image.empty() ? std::string() : " (" + image + ")") + " hit the " + (job_hit ? "tree's" : "per-process") +
                    " commit limit of " + std::to_string(memory_limit_hit.at("limitMb").get<long long>()) + " MB (peak process commit " +
                    std::to_string(memory_limit_hit.at("peakProcessCommitMb").get<long long>()) + " MB, tree " +
                    std::to_string(memory_limit_hit.at("peakJobCommitMb").get<long long>()) + " MB)" +
                    (still_running ? " -- killing its process tree by recorded pid (" + (pid.has_value() ? std::to_string(*pid) : std::string("?")) + ")"
                                   : std::string(" -- the tree had already exited")) +
                    ", job fails with reason=memory-limit\n";
                if (log_file.is_open())
                {
                    log_file << line;
                    log_file.flush();
                }
                append_output_to_tail(tail, pending, line);
                full_text += line;
            };
            for (;;)
            {
                // The browser footprint: first sample right
                // after the spawn, then one per interval until the exit.
                if (footprint != nullptr && Orchestrator::Clock::now() >= next_footprint_sample)
                {
                    sample_browser_footprint(*footprint, **process);
                    next_footprint_sample = Orchestrator::Clock::now() + browser_footprint_sample_interval();
                }
                auto exit_code_opt = (*process)->wait(500);
                std::string chunk = (*process)->read_output();
                if (!chunk.empty())
                {
                    if (log_file.is_open())
                    {
                        log_file << chunk;
                        log_file.flush();
                    }
                    append_output_to_tail(tail, pending, chunk);
                    full_text += chunk;
                    summary_tracker.feed(chunk);
                    if (!summary_tracker.final_summary_seen())
                    {
                        summary_seen_at.reset(); // a pre-plan legacy match the plan has since disowned
                    }
                    else if (!summary_seen_at)
                    {
                        summary_seen_at = Orchestrator::Clock::now();
                    }
                }
                if (!exit_code_opt.has_value() && !linger_killed && summary_seen_at &&
                    Orchestrator::Clock::now() - *summary_seen_at > summary_linger)
                {
                    linger_killed = true;
                    const std::string line = "Kaarne: build job " + job_id + ": the process printed its `" +
                        std::string(kDoctestSummaryMarker) + "` summary " +
                        std::to_string(std::chrono::duration_cast<std::chrono::milliseconds>(summary_linger).count()) +
                        " ms ago and is still alive (pid " + (pid.has_value() ? std::to_string(*pid) : std::string("?")) +
                        ") -- treating it as a crashed exit: killing its process tree by recorded pid, job fails with "
                        "reason=crashed\n";
                    if (log_file.is_open())
                    {
                        log_file << line;
                        log_file.flush();
                    }
                    append_output_to_tail(tail, pending, line);
                    full_text += line;
                    linger_reason = "crashed";
                    (void)Orchestrator::BuildJobRegistry::instance().cancel_if_present(job_id);
                }
                if (watch_memory_limit && !exit_code_opt.has_value() && !linger_killed)
                {
                    const Orchestrator::JobMemoryUsage usage = (*process)->memory_usage();
                    if (!usage.hits.empty())
                    {
                        linger_killed = true;
                        linger_reason = "memory-limit";
                        record_memory_limit_hit(usage, /*still_running=*/true);
                        (void)Orchestrator::BuildJobRegistry::instance().cancel_if_present(job_id);
                    }
                }
                if (step != nullptr && step->timeout_sec > 0 && !exit_code_opt.has_value() && !linger_killed &&
                    Orchestrator::Clock::now() - job_started_at > std::chrono::seconds(step->timeout_sec))
                {
                    linger_killed = true;
                    linger_reason = "timeout";
                    const std::string line = "Kaarne: build job " + job_id + ": still running after " + std::to_string(step->timeout_sec) +
                        " s (the profile's timeoutSec) -- killing its process tree by recorded pid (" +
                        (pid.has_value() ? std::to_string(*pid) : std::string("?")) + "), job fails with reason=timeout\n";
                    if (log_file.is_open())
                    {
                        log_file << line;
                        log_file.flush();
                    }
                    append_output_to_tail(tail, pending, line);
                    full_text += line;
                    (void)Orchestrator::BuildJobRegistry::instance().cancel_if_present(job_id);
                }
                if (watch_test_child && !exit_code_opt.has_value() && !linger_killed)
                {
                    const auto now = Orchestrator::Clock::now();
                    if (now >= next_test_child_check)
                    {
                        next_test_child_check = now + std::chrono::seconds(1);
                        bool test_child_alive = false;
                        for (const auto& member : (*process)->job_members())
                        {
                            if (member.pid != *pid && Orchestrator::image_rule_key(member.image) == test_child_key)
                            {
                                test_child_alive = true;
                                break;
                            }
                        }
                        if (test_child_alive)
                        {
                            test_child_seen = true;
                            test_child_gone_at.reset();
                        }
                        else if (test_child_seen && !test_child_gone_at)
                        {
                            test_child_gone_at = now;
                        }
                    }
                    if (test_child_gone_at && now - *test_child_gone_at > summary_linger)
                    {
                        linger_killed = true;
                        linger_reason = "test-child-gone";
                        const std::string line = "Kaarne: build job " + job_id + ": its " + test_child_image +
                            " child exited " + std::to_string(std::chrono::duration_cast<std::chrono::milliseconds>(summary_linger).count()) +
                            " ms ago but the wrapper (pid " + std::to_string(*pid) +
                            ") is still alive -- killing its process tree by recorded pid, job fails with reason=test-child-gone\n";
                        if (log_file.is_open())
                        {
                            log_file << line;
                            log_file.flush();
                        }
                        append_output_to_tail(tail, pending, line);
                        full_text += line;
                        (void)Orchestrator::BuildJobRegistry::instance().cancel_if_present(job_id);
                    }
                }
                if (exit_code_opt.has_value())
                {
                    std::string remainder = (*process)->read_output();
                    if (!remainder.empty())
                    {
                        if (log_file.is_open())
                        {
                            log_file << remainder;
                            log_file.flush();
                        }
                        append_output_to_tail(tail, pending, remainder);
                        full_text += remainder;
                        summary_tracker.feed(remainder);
                    }
                    exit_code = *exit_code_opt;
                    break;
                }
            }
            if (gate_hold != nullptr)
            {
                gate_hold->set_owner_pid(Orchestrator::current_process_pid());
            }

            // The tree's commit record, read once the root has
            // exited (the kernel's peaks outlive the members while we hold the
            // job). A limit hit the 500 ms turn above did not see -- V8 often
            // dies of the refused allocation first -- still fails the job with
            // reason=memory-limit, unless something else already ended it.
            const Orchestrator::JobMemoryUsage final_memory = (*process)->memory_usage();
            result.memory = job_memory_summary_json(final_memory);
            if (watch_memory_limit && !final_memory.hits.empty() && !linger_killed && !registry_entry->cancel_requested.load())
            {
                linger_killed = true;
                linger_reason = "memory-limit";
                record_memory_limit_hit(final_memory, /*still_running=*/false);
            }
            if (memory_limit_hit.is_object())
            {
                // The peaks at the end of the run, not at the moment of the hit.
                memory_limit_hit["peakProcessCommitMb"] = bytes_to_mb_ceil(final_memory.peak_process_bytes);
                memory_limit_hit["peakJobCommitMb"] = bytes_to_mb_ceil(final_memory.peak_job_bytes);
            }
            result.memory_limit_hit = memory_limit_hit;

            // The canary re-check, right after the process exits and
            // BEFORE log_file closes (so a mismatch line lands in the
            // real, on-disk log — read_build_log_tail's own `lastLines` —
            // not just this row's own bounded summary_json.tail), and
            // BEFORE the trailing-`pending`/tail bookkeeping just below so
            // this synthetic line goes through the exact same append_
            // output_to_tail path real subprocess output does (consistent
            // partial-line handling either way).
            std::optional<std::string> canary_mismatch;
            if (check_canary)
            {
                const auto canary_after = capture_canary_snapshot(working_dir);
                canary_mismatch = compare_canary_snapshots(canary_baseline, canary_after);
                nlohmann::json canary_result_json;
                if (canary_mismatch)
                {
                    canary_result_json = nlohmann::json{{"status", "mismatch"}, {"file", *canary_mismatch}};
                }
                else
                {
                    canary_result_json = nlohmann::json{{"status", "identical"}};
                }
                const std::string result_json = canary_result_json.dump();
                (void)write_queue->submit([&](Storage::Database& db) { return Storage::set_build_job_canary_result(db, job_id, result_json); }).get();
                if (canary_mismatch)
                {
                    const std::string line = "Kaarne: CANARY MISMATCH: " + *canary_mismatch +
                        " changed during this job (mtime/sha256 differ from job start) -- failing the job (reason=canary)\n";
                    if (log_file.is_open())
                    {
                        log_file << line;
                        log_file.flush();
                    }
                    append_output_to_tail(tail, pending, line);
                    full_text += line;
                }
            }

            // A failed job whose compilers a session drain ended (a killed cl.exe exits 1
            // with no text: ninja's bare `FAILED: [code=1]`) says so, in its log and as summary.reason.
            std::vector<Orchestrator::EndedProcessRecord> drain_ended;
            if (exit_code != 0)
            {
                drain_ended = Orchestrator::ended_processes_of_worktree(
                    Orchestrator::ended_processes_since(drain_ledger_mark), kaarne::utf8_string(working_dir), job_id);
                if (!drain_ended.empty())
                {
                    std::string sessions;
                    for (const auto& ended : drain_ended)
                    {
                        const std::string who = ended.session.empty() ? std::string("(recorded-process reap)") : ended.session;
                        if (sessions.find(who) == std::string::npos)
                        {
                            sessions += (sessions.empty() ? "" : ", ") + who;
                        }
                    }
                    const std::string line = "Kaarne: DRAIN KILL: " + std::to_string(drain_ended.size())
                        + " process(es) of this job's compiles (first: pid " + std::to_string(drain_ended.front().pid) + " "
                        + drain_ended.front().image + ") were ended by a session drain (" + sessions
                        + "), not by the compiler -- their FAILED steps carry no text (reason=killed-by-daemon-drain)\n";
                    if (log_file.is_open())
                    {
                        log_file << line;
                        log_file.flush();
                    }
                    append_output_to_tail(tail, pending, line);
                    full_text += line;
                }
            }

            if (!pending.empty())
            {
                tail.push_back(pending);
                if (tail.size() > kBuildLogTailLines)
                {
                    tail.pop_front();
                }
            }
            // DEFENCE IN DEPTH: the test process has exited; a postgres job's test
            // cluster that outlived it (binding failed, POSIX, a lost job) is stopped by identity BEFORE the
            // scratch tree is removed. What was found is written to the log/tail/full_text so the summary
            // (pgClusters) and the log show it -- never silent. See BuildStorage::reap_pg_clusters.
            BuildStorage::PgReapReport pg_reap;
            if (step != nullptr && step->storage != nullptr && step->storage->postgres() && !job_env.scratch_root.empty())
            {
                pg_reap = BuildStorage::reap_pg_clusters(job_env.scratch_root, step->storage->pg_root);
                for (const auto& cluster_line : pg_reap.log_lines())
                {
                    const std::string line = cluster_line + "\n";
                    if (log_file.is_open())
                    {
                        log_file << line;
                        log_file.flush();
                    }
                    append_output_to_tail(tail, pending, line);
                    full_text += line;
                }
            }
            if (log_file.is_open())
            {
                log_file.close();
            }

            // ENV RULE — the process has exited, so the
            // scratch dir's five roots can never be read by this job's
            // child again. Removed here, before the row is marked
            // terminal, so a caller long-polling `wait` never observes a
            // terminal status while the scratch dir might still be
            // present on disk.
            scratch_cleanup(pg_reap.keep_dirs);

            // A deliberate operator cancel sets
            // cancel_requested on this SAME Entry before calling kill()
            // through it — checked here, once, right after the wait loop
            // above breaks, so a cancelled job's own exit_code never gets
            // misreported as an ordinary succeeded/failed outcome.
            //
            // A canary mismatch overrides even a clean exit_code (a
            // build that "succeeded" against a launcher/preset/sccache
            // binary that changed mid-run proved nothing) AND a deliberate
            // cancel (acceptance (3): "a mismatch sets job status failed,
            // reason=canary" -- unconditionally).
            // A linger kill (above) is a crash, never an
            // operator cancel, even though it went through the same
            // cancel_if_present tier (which sets cancel_requested).
            summary_tracker.finish();
            result.summary_structured = summary_tracker.structured();
            if (result.summary_structured)
            {
                result.top_level_summary_lines = summary_tracker.doctest_lines();
            }
            result.doctest_lines = summary_tracker.doctest_lines();

            const bool cancel_requested = registry_entry->cancel_requested.load();
            const std::string status = (canary_mismatch || linger_killed)
                ? "failed"
                : cancel_requested ? "cancelled" : (exit_code == 0) ? "succeeded" : "failed";
            nlohmann::json summary{{"tail", nlohmann::json(std::vector<std::string>(tail.begin(), tail.end()))}};
            if (canary_mismatch)
            {
                summary["reason"] = "canary";
            }
            else if (linger_killed)
            {
                summary["reason"] = linger_reason;
            }
            else if (cancel_requested && !registry_entry->cancel_reason.empty())
            {
                // written before cancel_requested flipped,
                // never after (Entry::cancel_reason's own comment).
                summary["reason"] = registry_entry->cancel_reason;
                result.cancel_reason = registry_entry->cancel_reason;
            }
            else if (status == "failed" && !drain_ended.empty())
            {
                // See the DRAIN KILL log line above.
                summary["reason"] = "killed-by-daemon-drain";
                nlohmann::json kills = nlohmann::json::array();
                for (const auto& ended : drain_ended)
                {
                    if (kills.size() >= 32)
                    {
                        break;
                    }
                    kills.push_back({{"pid", ended.pid}, {"image", ended.image}, {"session", ended.session}});
                }
                summary["drainKills"] = std::move(kills);
                summary["drainKillCount"] = drain_ended.size();
            }
            // A structured run's doctestLines are the top-level
            // block only, recorded now (the compact response reads them back
            // instead of re-scanning a log that also holds nested lines). A
            // legacy run stores nothing: its log scan is unchanged.
            if (result.summary_structured)
            {
                summary["doctestLines"] = result.doctest_lines;
            }
            // Every job's tree commit record, and the hit.
            summary["memory"] = result.memory;
            if (result.memory_limit_hit.is_object())
            {
                summary["memoryLimit"] = result.memory_limit_hit;
            }
            if (step != nullptr && step->storage != nullptr && BuildStorage::records_provenance(*step->storage))
            {
                // Only a doctest step proves (or fails to prove) the
                // backend: a configure/build step, the bare-env web/desktop
                // pre-phases, and an `all` chain that stopped before its test
                // step (no doctest output in its log) never record a bannerMismatch.
                const bool test_phase_ran = (action == "test" || action == "all") && !step->bare_env &&
                    full_text.find("[doctest] ") != std::string::npos;
                summary["storage"] = BuildStorage::summary_json(*step->storage, full_text, test_phase_ran);
                BuildStorage::add_pg_clusters_summary(summary, full_text);
            }
            if (finish_row)
            {
                (void)write_queue->submit([&](Storage::Database& db) { return Storage::finish_build_job(db, job_id, status, exit_code, row_summary_dump(summary)); })
                    .get();
            }
            result.tail.assign(tail.begin(), tail.end());
            if (summary.contains("reason"))
            {
                result.reason = summary["reason"].get<std::string>();
            }

            result.status = status;
            result.exit_code = exit_code;
            result.full_log_text = std::move(full_text);
            return result;
        }

        // ------------------------------------------------------------------
        // gate policy as data: the parser
        // and the verdict state machine the job thread applies after a
        // TOP-LEVEL `test` job's own run_job_to_completion call returns.
        // ------------------------------------------------------------------

        struct GateSummary
        {
            bool matched = false;
            int total = 0;
            int passed = 0;
            int failed = 0;
            int skipped = 0;
        };

        // Ported from scripts/run-tests.sh's own SUMMARY_RE (:62)/
        // parse_summary (:252) — the LAST match in `text` wins, never a
        // partial pre-halt summary a watchdog abort or an early crash
        // might leave printed earlier in the same log (that script's own
        // :373-378 comment). See BuildProfile.hpp's own BuildProfileGate
        // comment for the three group-count shapes this dispatches on
        // (4 = doctest total/passed/failed/skipped, 3 = ctest percent/
        // failed/total, 2 = cargo passed/failed) — anything else is an
        // honest parse failure (`matched=false`), never a guess.
        [[nodiscard]] GateSummary parse_gate_summary(const std::string& text, const std::string& pattern)
        {
            GateSummary out;
            if (pattern.empty())
            {
                return out;
            }
            try
            {
                const std::regex re(pattern);
                auto begin = std::sregex_iterator(text.begin(), text.end(), re);
                const auto end = std::sregex_iterator();
                std::smatch last;
                bool found = false;
                for (auto it = begin; it != end; ++it)
                {
                    last = *it;
                    found = true;
                }
                if (!found)
                {
                    return out;
                }
                // last[0] is the whole match; capture groups start at [1].
                const std::size_t groups = last.size() - 1;
                if (groups == 4)
                {
                    out.total = std::stoi(last[1].str());
                    out.passed = std::stoi(last[2].str());
                    out.failed = std::stoi(last[3].str());
                    out.skipped = std::stoi(last[4].str());
                    out.matched = true;
                }
                else if (groups == 3)
                {
                    // ctest: (percent, failed, total) — group [1] (percent)
                    // is deliberately unused.
                    out.failed = std::stoi(last[2].str());
                    out.total = std::stoi(last[3].str());
                    out.passed = out.total - out.failed;
                    out.matched = true;
                }
                else if (groups == 2)
                {
                    // cargo: (passed, failed)
                    out.passed = std::stoi(last[1].str());
                    out.failed = std::stoi(last[2].str());
                    out.total = out.passed + out.failed;
                    out.matched = true;
                }
                // else: an unsupported group count -- matched stays false.
            }
            catch (const std::exception&)
            {
                out = GateSummary{};
            }
            return out;
        }

        // ONE step's summary. A
        // structured run (case-progress plan seen) is judged on its top-level
        // process's own block only: none printed (killed, crashed silently)
        // is an honest `matched=false`, never the LAST nested child line the
        // whole-text match would find (exclusive "total=4" from a
        // nested `4 | 4 passed` after the top-level process was killed). A
        // legacy run keeps the last-match-wins parse over its whole text.
        [[nodiscard]] GateSummary parse_run_summary(const RunToCompletionResult& result, const std::string& pattern)
        {
            if (!result.summary_structured)
            {
                return parse_gate_summary(result.full_log_text, pattern);
            }
            std::string block;
            for (const auto& line : result.top_level_summary_lines)
            {
                block += line;
                block += '\n';
            }
            return parse_gate_summary(block, pattern);
        }

        // A run whose process was killed as hung/crashed
        // (the summary-linger or test-child-gone watchdog) is red whatever
        // its summary says: a crash is never green and never a flake to rerun.
        [[nodiscard]] bool run_reason_is_crash(const std::string& reason)
        {
            return reason == "crashed" || reason == "test-child-gone";
        }

        // The FIRST line of `text` matching the profile's watchdog regex
        // (capped), or nullopt. gate_watchdog_hit is the bool view of it.
        [[nodiscard]] std::optional<std::string> gate_watchdog_line(const std::string& text, const std::string& pattern)
        {
            if (pattern.empty())
            {
                return std::nullopt;
            }
            try
            {
                const std::regex re(pattern);
                std::istringstream stream(text);
                std::string line;
                while (std::getline(stream, line))
                {
                    if (!line.empty() && line.back() == '\r')
                    {
                        line.pop_back();
                    }
                    if (std::regex_search(line, re))
                    {
                        return cap_log_line(sanitize_utf8_lossy(line), 300);
                    }
                }
            }
            catch (const std::exception&)
            {
            }
            return std::nullopt;
        }

        [[nodiscard]] bool gate_watchdog_hit(const std::string& text, const std::string& pattern)
        {
            return gate_watchdog_line(text, pattern).has_value();
        }

        // The doctest console reporter's own block shape, as
        // far as failingTests[] needs it:
        //   ===============================================================================
        //   <file>(<line>):
        //   [DESCRIPTION: ...]
        //   TEST SUITE: <suite>
        //   TEST CASE:  <name>
        //   <blank>
        //   <file>(<line>): ERROR: CHECK( ... ) is NOT correct!      <- ONLY a failing case has this
        //   <seconds> s: <name>                                      <- `-d`: closes the block
        // The header alone proves nothing: a PASSING case that wrote to stdout/stderr (every exclusive-phase
        // real-process case does) gets the same header, and a sharded concurrent phase prefixes every line
        // with `[s<n>] `. A name counts as failing only when an assertion-failure line follows its header
        // in the same block of the same shard stream.
        [[nodiscard]] std::pair<int, std::string_view> split_shard_prefix(std::string_view line)
        {
            // `[s<digits>] <rest>` -> (digits, rest); anything else -> (-1, line).
            if (line.size() > 4 && line[0] == '[' && line[1] == 's')
            {
                std::size_t i = 2;
                int shard = 0;
                while (i < line.size() && std::isdigit(static_cast<unsigned char>(line[i])) != 0 && i < 8)
                {
                    shard = shard * 10 + (line[i] - '0');
                    ++i;
                }
                if (i > 2 && i + 1 < line.size() && line[i] == ']' && line[i + 1] == ' ')
                {
                    return {shard, line.substr(i + 2)};
                }
            }
            return {-1, line};
        }

        [[nodiscard]] bool compact_all_digits(std::string_view text)
        {
            return !text.empty() && std::all_of(text.begin(), text.end(), [](char c) { return c >= '0' && c <= '9'; });
        }

        // `<path>(<line>): ERROR: ...` / `... FATAL ERROR: ...` / `<path>:<line>: ERROR: ...`, flush left.
        [[nodiscard]] bool compact_line_is_doctest_assertion_failure(std::string_view line)
        {
            if (line.empty() || line.front() == ' ' || line.front() == '\t')
            {
                return false;
            }
            for (const std::string_view marker : {std::string_view(": ERROR:"), std::string_view(": FATAL ERROR:")})
            {
                const auto pos = line.find(marker);
                if (pos == std::string_view::npos || pos == 0)
                {
                    continue;
                }
                const std::string_view head = line.substr(0, pos);
                if (head.back() == ')')
                {
                    const auto open = head.rfind('(');
                    if (open != std::string_view::npos && compact_all_digits(head.substr(open + 1, head.size() - open - 2)))
                    {
                        return true;
                    }
                }
                const auto colon = head.rfind(':');
                if (colon != std::string_view::npos && compact_all_digits(head.substr(colon + 1)))
                {
                    return true;
                }
            }
            return false;
        }

        // `0.706966 s: <case name>` -- doctest's `-d` line, the last line of a case's block.
        [[nodiscard]] bool compact_line_is_doctest_duration(std::string_view line)
        {
            const auto end = line.find_first_not_of("0123456789.");
            return end != std::string_view::npos && end > 0 && line.substr(end).starts_with(" s: ");
        }

        [[nodiscard]] bool compact_line_is_doctest_separator(std::string_view line)
        {
            return line.size() >= 20 && line.find_first_not_of('=') == std::string_view::npos;
        }

        // Shared by extract_failed_case_names (the rerun-alone chain) and scan_compact_log_evidence
        // (failingTests[]): feed it the log line by line; it returns the case name the moment an
        // assertion-failure line shows up inside that case's open block, per shard stream.
        // The header alone proves nothing.
        struct DoctestFailedCaseTracker
        {
            std::map<int, std::string> open_cases; // shard (-1 = unprefixed) -> the TEST CASE header whose block is open
            std::map<int, std::string> last_finished; // shard -> the case of the latest `<seconds> s: <name>` duration line

            // doctest prints `Test case exceeded time limit of N!` right AFTER the case's duration line, and a timed-out
            // case may have 0 failed assertions (feed() never names it). Call it AFTER feed() on the same line: it names the case of the
            // shard's latest duration line when `line` is that timeout line (a TEST CASE header clears it, so a timeout line without its own
            // duration line names nothing). extract_failed_case_names (the rerun-alone chain) does not
            // call it -- a timeout is never a flake, so it stays out of the rerun target.
            [[nodiscard]] std::optional<std::string> timed_out_case(std::string_view line) const
            {
                const auto [shard, body] = split_shard_prefix(line);
                if (!body.starts_with("Test case exceeded time limit"))
                {
                    return std::nullopt;
                }
                const auto it = last_finished.find(shard);
                if (it == last_finished.end() || it->second.empty())
                {
                    return std::nullopt;
                }
                return it->second;
            }

            [[nodiscard]] std::optional<std::string> feed(std::string_view line)
            {
                const auto [shard, body] = split_shard_prefix(line);
                auto& open_case = open_cases[shard];
                if (body.starts_with("TEST CASE:"))
                {
                    std::string name(body.substr(10));
                    const auto start = name.find_first_not_of(" \t");
                    const auto stop = name.find_last_not_of(" \t\r\n");
                    open_case = start == std::string::npos ? std::string() : name.substr(start, stop - start + 1);
                    // A new case began on this shard, so the previous case's duration line no longer applies: a timeout
                    // line with no duration line of its own must not be attributed to the shard's previous finished case.
                    last_finished.erase(shard);
                }
                else if (compact_line_is_doctest_separator(body) || compact_line_is_doctest_duration(body))
                {
                    if (!compact_line_is_doctest_separator(body))
                    {
                        const auto marker = body.find(" s: ");
                        last_finished[shard] = std::string(body.substr(marker + 4));
                    }
                    open_case.clear();
                }
                else if (!open_case.empty() && compact_line_is_doctest_assertion_failure(body))
                {
                    return open_case;
                }
                return std::nullopt;
            }
        };

        // doctest's console reporter prints "TEST CASE:  <name>" as the
        // header of ANY case that wrote output -- passing ones too (every
        // exclusive-phase real-process case does) -- so the header alone
        // names nothing (the same holds for failingTests[]). A name counts only when an ERROR / FATAL ERROR
        // assertion line follows inside the same block of the same shard
        // stream (DoctestFailedCaseTracker). Collects every DISTINCT such
        // name, in order. Kaarne's own committed test command
        // (`build/kaarne_tests.exe -d`, `.kaarne/build.json`) never passes
        // `--reporters=junit`, so this -- not run-tests.sh's own junit-XML
        // extraction -- is the signal available here.
        [[nodiscard]] std::vector<std::string> extract_failed_case_names(const std::string& text)
        {
            std::vector<std::string> names;
            DoctestFailedCaseTracker tracker;
            std::istringstream stream(text);
            std::string line;
            while (std::getline(stream, line))
            {
                if (!line.empty() && line.back() == '\r')
                {
                    line.pop_back();
                }
                if (auto failed = tracker.feed(line);
                    failed && std::find(names.begin(), names.end(), *failed) == names.end())
                {
                    names.push_back(std::move(*failed));
                }
            }
            return names;
        }

        // Neutralizes a comma or a non-ASCII byte into doctest's own `*`
        // wildcard for a `-tc=` filter argument: doctest's own
        // parseCommaSepArgs splits -tc's VALUE on a bare comma (a real
        // TEST_CASE name containing one, e.g. Tools::drain_and_reap_
        // sessions', would otherwise be sliced into sub-patterns that
        // match nothing), and a non-ASCII argv byte doesn't reliably
        // round-trip through CreateProcess on Windows. Same neutralization
        // scripts/run-tests.sh's own build_isolate_tc_pattern applies —
        // deliberately WITHOUT that script's own `-ltc` dry-run uniqueness
        // verification (count_tc_matches): a documented simplification,
        // not an oversight.
        [[nodiscard]] std::string build_tc_pattern(const std::string& case_name)
        {
            std::string out;
            out.reserve(case_name.size());
            for (unsigned char c : case_name)
            {
                out += (c == ',' || c > 127) ? '*' : static_cast<char>(c);
            }
            std::string collapsed;
            collapsed.reserve(out.size());
            for (char c : out)
            {
                if (c == '*' && !collapsed.empty() && collapsed.back() == '*')
                {
                    continue;
                }
                collapsed += c;
            }
            return collapsed;
        }

        // Creates a FRESH build_job row (attempt_of=parent_ctx.job_id,
        // action="test") and runs `command` to completion against it
        // via run_job_to_completion — deliberately bypassing
        // BuildJobScheduler entirely: this call happens INLINE, from
        // inside the parent's own already-running job thread, which is
        // itself still holding the ONE Test-class scheduler slot for this
        // (class, key) — a rerun that requested its own slot through
        // try_start_or_enqueue would queue forever behind the very job
        // thread that's trying to spawn it. nullopt on a row-creation
        // failure (logged, never thrown) — the caller treats that the same
        // as any other inconclusive outcome.
        [[nodiscard]] std::optional<RunToCompletionResult> run_gate_rerun_job(
            Storage::WriteQueue* write_queue, const BuildJobSpawnContext& parent_ctx, Platform::CommandSpec command)
        {
            Storage::BuildJobDraft draft{
                .session_id = parent_ctx.session_id,
                .origin_kind = parent_ctx.origin_kind,
                .origin_id = parent_ctx.origin_id,
                .repo_id = parent_ctx.repo_id,
                .working_dir = kaarne::utf8_string(parent_ctx.working_dir),
                .runner = "local",
                .action = "test",
                .system = parent_ctx.system,
                .targets_json = "",
                .head_sha = parent_ctx.head_sha,
                .attempt_of = parent_ctx.job_id,
            };
            auto job_id = write_queue->submit([&](Storage::Database& db) { return Storage::create_build_job(db, draft); }).get();
            if (!job_id)
            {
                std::cerr << "Kaarne: gate rerun create_build_job failed for parent " << parent_ctx.job_id << ": " << job_id.error().message
                          << std::endl;
                return std::nullopt;
            }
            // A rerun runs the suite again under the PARENT's
            // still-held gate lock -- owner.txt follows each rerun child.
            // The rerun carries the PARENT's storage config unchanged (env, provenance line, summary.storage).
            JobStepOptions step;
            step.storage = &parent_ctx.storage;
            return run_job_to_completion(write_queue, *job_id, parent_ctx.working_dir, std::move(command), /*action=*/"test", /*on_started=*/{},
                parent_ctx.gate_hold, /*check_canary=*/false, &step);
        }

        // A single run's own verdict, ignoring the rerun-chain policy
        // entirely (used both for a rerun child's own row and as a
        // building block for evaluate_gate_verdict below): watchdog wins
        // over everything, then an unparsed summary is `inconclusive`,
        // then 0 failed is `green`, anything else is `red`.
        [[nodiscard]] std::string simple_run_verdict(const RunToCompletionResult& result, const kaarne::Build::BuildProfileGate& gate)
        {
            if (gate_watchdog_hit(result.full_log_text, gate.watchdogRegex) || run_reason_is_crash(result.reason))
            {
                return "red";
            }
            const GateSummary summary = parse_run_summary(result, gate.summaryRegex);
            if (!summary.matched)
            {
                return "inconclusive";
            }
            if (summary.failed == 0 && result.status != "succeeded")
            {
                return "inconclusive";
            }
            return summary.failed == 0 ? "green" : "red";
        }

        // The one-red rerun chain: `case_name` alone `gate.
        // singleRedRerunAlone` times (any alone failure stops immediately
        // — "fails alone = real", never a free pass
        // even for a `loadTolerant`-listed name), then — if every alone
        // rerun passed and `gate.singleRedRequiresGreenFull` — one plain
        // full-suite rerun. Returns the FINAL verdict for the top-level
        // job; every rerun child's own row also gets its own simple
        // verdict written (board visibility), independent of this return
        // value.
        [[nodiscard]] std::string run_single_red_rerun_chain(
            Storage::WriteQueue* write_queue, const BuildJobSpawnContext& ctx, const kaarne::Build::BuildProfileGate& gate,
            const std::string& case_name)
        {
            const std::string pattern = build_tc_pattern(case_name);
            // Quoted as ONE token (`"-tc=<pattern>"`), not bare `-tc=` +
            // pattern -- a real doctest TEST CASE name is virtually always
            // multi-word (every name in this repo's own gate.loadTolerant
            // list is), and this whole string becomes a literal cmd.exe
            // command line (run_job_to_completion -> AgentProcess::spawn
            // -> CreateProcessW) with NO shell-level quoting applied by
            // this codebase anywhere else in the chain -- an unquoted
            // pattern with spaces would otherwise be split into several
            // separate argv tokens, and only the first word would ever
            // reach doctest's own -tc parser. (that
            // one always-wrapped token is now build_job_rerun_command's
            // `-tc=` argument; the Windows line is byte-identical.)
            const Platform::CommandSpec alone_command = build_job_rerun_command(ctx.resolved_test_command, pattern);
            const int rerun_count = std::max(1, gate.singleRedRerunAlone);

            for (int i = 0; i < rerun_count; ++i)
            {
                auto rerun = run_gate_rerun_job(write_queue, ctx, alone_command);
                if (!rerun)
                {
                    return "inconclusive";
                }
                // A rerun proves the parent's backend too.
                const std::string child_verdict = BuildStorage::gate_verdict_with_banner(
                    simple_run_verdict(*rerun, gate), BuildStorage::check_banner(ctx.storage, rerun->full_log_text));
                (void)write_queue->submit([&](Storage::Database& db) { return Storage::set_build_job_verdict(db, rerun->job_id, child_verdict); }).get();
                if (child_verdict != "green")
                {
                    // The lone red failed alone again (or this rerun
                    // itself was unparseable/watchdog'd) -- stop
                    // immediately, no further alone attempts, no full
                    // rerun.
                    return child_verdict;
                }
            }

            if (!gate.singleRedRequiresGreenFull)
            {
                return "green_after_rerun";
            }

            auto full = run_gate_rerun_job(write_queue, ctx, build_job_rerun_command(ctx.resolved_test_command));
            if (!full)
            {
                return "inconclusive";
            }
            // The CHILD row's own verdict describes only THAT run's own
            // outcome (green/red/inconclusive, same tier as every alone
            // rerun's own child verdict above) -- "green_after_rerun" is a
            // CHAIN-level concept ("this whole chain concluded clean after
            // a prior red") that only ever applies to the PARENT row,
            // never overwritten onto a child's own.
            const std::string full_simple_verdict = BuildStorage::gate_verdict_with_banner(
                simple_run_verdict(*full, gate), BuildStorage::check_banner(ctx.storage, full->full_log_text));
            (void)write_queue->submit([&](Storage::Database& db) { return Storage::set_build_job_verdict(db, full->job_id, full_simple_verdict); }).get();
            return full_simple_verdict == "green" ? "green_after_rerun" : full_simple_verdict;
        }

        // The top-level entry point: applies `ctx.gate` to `primary` (the
        // just-finished top-level `test` job's own result) and writes the
        // resulting verdict onto `ctx.job_id`'s own row. Returns the
        // verdict string purely so the caller (run_build_job_in_
        // background) can fold it into its own origin-task note without a
        // second DB round trip.
        void append_line_to_job_log(const std::string& log_path, const std::string& text); // defined below (uses it here)

        [[nodiscard]] std::string evaluate_gate_verdict(
            Storage::WriteQueue* write_queue, const BuildJobSpawnContext& ctx, const RunToCompletionResult& primary)
        {
            const auto& gate = *ctx.gate;
            std::string verdict;
            if (gate_watchdog_hit(primary.full_log_text, gate.watchdogRegex) || run_reason_is_crash(primary.reason))
            {
                verdict = "red";
            }
            else
            {
                const GateSummary summary = parse_run_summary(primary, gate.summaryRegex);
                const int max_reds = std::max(1, gate.maxRedsBeforeStop);
                if (!summary.matched)
                {
                    verdict = "inconclusive";
                }
                else if (summary.failed == 0)
                {
                    verdict = "green";
                }
                else if (summary.failed >= max_reds)
                {
                    verdict = "red";
                }
                else if (summary.failed == 1)
                {
                    auto failed_names = extract_failed_case_names(primary.full_log_text);
                    // Never guess which case to rerun when the log doesn't
                    // uniquely identify exactly one -- an honest
                    // `inconclusive` beats a wrong rerun target.
                    verdict = failed_names.size() == 1 ? run_single_red_rerun_chain(write_queue, ctx, gate, failed_names.front())
                                                        : "inconclusive";
                }
                else
                {
                    // More than one red but under maxRedsBeforeStop (only
                    // reachable with a non-default maxRedsBeforeStop > 2)
                    // -- the automatic rerun path is reserved for EXACTLY
                    // one named case; anything else stops here.
                    verdict = "red";
                }
            }
            // The suite must prove the job config's backend
            // (BuildStorage::check_banner); otherwise never a green.
            if (const auto check = BuildStorage::check_banner(ctx.storage, primary.full_log_text); !check.ok)
            {
                const std::string before = verdict;
                verdict = BuildStorage::gate_verdict_with_banner(verdict, check);
                if (verdict != before)
                {
                    append_line_to_job_log(primary.log_path, "Kaarne: STORAGE PROVENANCE: " + check.reason + " -- verdict " + before + " -> " + verdict + "\n");
                }
            }
            // "green" means the run itself succeeded too: a
            // 0-failed summary from a job that failed/was cancelled anyway
            // (canary mismatch, an operator cancel, a non-zero exit) proves
            // nothing. A crash reason was already red above.
            if (verdict == "green" && primary.status != "succeeded")
            {
                verdict = "inconclusive";
            }
            (void)write_queue->submit([&](Storage::Database& db) { return Storage::set_build_job_verdict(db, ctx.job_id, verdict); }).get();
            return verdict;
        }

        // ------------------------------------------------------------------
        // The ONE place a gate attestation is judged and written, shared by
        // the automatic half (record_build_job_attestation, a succeeded
        // `test`/`all` job) and the manual half (`build action=attest`, a
        // hand-run log). Before this the two halves applied two different
        // rules to the same evidence: the manual verb compared the log's
        // case count against ONE machine-wide "last attested count" (any
        // branch, any lineage), so a lane gating a branch with FEWER cases
        // than another concurrent lane's branch was refused by attest while
        // the daemon had already auto-attested the very same log.
        //
        // What is judged here (callers keep only their PROVENANCE checks:
        // owning session, HEAD == commit, HEAD not moved, log ownership and
        // mtime):
        //   1. the summary: present, 0 failed, > 0 cases. For a two-phase
        //      job the summary is the daemon's labelled
        //      COMBINED `[doctest] test cases:` line -- the LAST one in the
        //      log, the SUM of both phases -- so the case count compared and
        //      recorded is the per-job total, never one slice's.
        //   2. FILTERED RUN: a doctest filter option (-tc= / -ts= / -sf= and
        //      their -exclude and long forms) on the command line the gate
        //      ran with is never a full gate. The command line comes from
        //      what the caller can vouch for (`command_line_evidence`: the
        //      phase args a daemon job ran with) plus the log's own command
        //      echoes (see find_gate_filter_option).
        //   3. PER-LINEAGE COUNT WATERMARK (hand-run logs only): fewer cases
        //      than the highest attestation whose commit is an ANCESTOR of
        //      (or the same as) the log's commit is a partial run (a crash,
        //      an un-echoed filter). Attestations on sibling branches never
        //      count -- another lane adding tests is not evidence that this
        //      lane lost some. The log commit's OWN attestations always
        //      count (the fallback when git cannot answer about another
        //      commit -- that candidate is then simply left out). A
        //      daemon job skips this step (`enforce_count_watermark` false):
        //      it ran the profile's own suite itself, so a lower count is
        //      genuine test removal, and the daemon's attestation is the
        //      documented way to record that new count.
        // Runs on the caller's thread; reads and the insert go through
        // write_queue->submit(...).get() (never dispatch_mutex_ -- a manual
        // caller wraps this in UnlockForSlowIo; the job thread has none).
        // ------------------------------------------------------------------
        struct GateAttestationRequest
        {
            std::string session_id;
            std::string commit_sha;
            std::string source; // "build_job" | "manual"
            std::string log_path;
            std::string build_job_id;
            std::optional<std::int64_t> repo_id;
            std::filesystem::path working_dir; // git context for the ancestry walk
            std::optional<DoctestGateSummary> summary; // the log's LAST summary line
            std::string log_text;                       // scanned for command echoes; may be empty
            std::string command_line_evidence;          // e.g. a daemon job's phase args; may be empty
            bool enforce_count_watermark = false;
            // "full" (default) | "lane". A lane row (a scoped
            // light job, source "build_job" only) carries base_sha = the lane
            // tip and ignores `selection_flags` -- the job's own selection
            // tokens (TestScope::selection_flag_tokens) -- when it looks for a
            // doctest filter option. A "full" request passes none: any -tc=/
            // -ts=/-sf= still refuses it.
            std::string scope = "full";
            std::string base_sha;
            std::vector<std::string> selection_flags;
        };

        struct GateAttestationDecision
        {
            std::string attestation_id; // set on success
            std::string refusal;        // set on refusal (never an internal failure)
            std::string internal_error; // set when the write itself failed
        };

        [[nodiscard]] bool is_doctest_filter_token(std::string_view token)
        {
            while (!token.empty() && (token.front() == '"' || token.front() == '\''))
            {
                token.remove_prefix(1);
            }
            if (token.empty() || token.front() != '-')
            {
                return false;
            }
            token.remove_prefix(1);
            if (!token.empty() && token.front() == '-')
            {
                token.remove_prefix(1);
            }
            const auto eq = token.find('=');
            if (eq == std::string_view::npos)
            {
                return false;
            }
            const std::string name = lowercase_ascii(std::string(token.substr(0, eq)));
            static constexpr std::array<std::string_view, 12> kFilterOptions = {
                "tc", "tce", "ts", "tse", "sf", "sfe", "test-case", "test-case-exclude", "test-suite", "test-suite-exclude", "source-file",
                "source-file-exclude"};
            return std::find(kFilterOptions.begin(), kFilterOptions.end(), std::string_view(name)) != kFilterOptions.end();
        }

        // A token the caller vouches for as the job's OWN
        // selection flag (TestScope::selection_flag_tokens) is not a filter.
        // Compared exactly after dropping quotes and the ')' that closes a
        // GATE-SLICES banner's KAARNE_TEST_ARGS=(...). Any other filter option
        // still counts.
        [[nodiscard]] bool is_ignored_selection_flag(std::string_view token, const std::vector<std::string>& ignorable)
        {
            while (!token.empty() && (token.front() == '"' || token.front() == '\''))
            {
                token.remove_prefix(1);
            }
            while (!token.empty() && (token.back() == '"' || token.back() == '\'' || token.back() == ')'))
            {
                token.remove_suffix(1);
            }
            return std::find(ignorable.begin(), ignorable.end(), token) != ignorable.end();
        }

        [[nodiscard]] std::string first_filter_token_in(std::string_view command_line, const std::vector<std::string>& ignorable = {})
        {
            std::size_t pos = 0;
            while (pos < command_line.size())
            {
                while (pos < command_line.size() && std::isspace(static_cast<unsigned char>(command_line[pos])))
                {
                    ++pos;
                }
                const std::size_t begin = pos;
                while (pos < command_line.size() && !std::isspace(static_cast<unsigned char>(command_line[pos])))
                {
                    ++pos;
                }
                if (pos > begin && is_doctest_filter_token(command_line.substr(begin, pos - begin)) &&
                    !is_ignored_selection_flag(command_line.substr(begin, pos - begin), ignorable))
                {
                    return std::string(command_line.substr(begin, pos - begin));
                }
            }
            return {};
        }

        // The first doctest filter option found on a COMMAND ECHO in `text`,
        // or "". A log line counts as a command echo only when it STARTS with
        // the test binary (`kaarne_tests`, any directory/.exe, after an
        // optional prompt mark) or with the daemon's own phase banner
        // ("Kaarne: GATE-SLICES phase ... KAARNE_TEST_ARGS=<args>"; DaemonBanner.hpp, the one prefix). Anything
        // else -- notably the test-case NAME lines a full gate prints, some
        // of which discuss `-tc=` -- is never scanned: a green full gate
        // must never refuse itself.
        [[nodiscard]] std::string find_gate_filter_option(std::string_view text, const std::vector<std::string>& ignorable = {})
        {
            std::size_t pos = 0;
            while (pos <= text.size())
            {
                const std::size_t nl = text.find('\n', pos);
                const std::size_t end = nl == std::string_view::npos ? text.size() : nl;
                std::string_view line = text.substr(pos, end - pos);
                pos = nl == std::string_view::npos ? text.size() + 1 : nl + 1;
                while (!line.empty() && (std::isspace(static_cast<unsigned char>(line.front())) || line.front() == '>' || line.front() == '$' ||
                                            line.front() == '+' || line.front() == '#'))
                {
                    line.remove_prefix(1);
                }
                while (!line.empty() && std::isspace(static_cast<unsigned char>(line.back())))
                {
                    line.remove_suffix(1);
                }
                bool command_echo = false;
                std::string_view scan = line;
                if (kaarne::Build::is_daemon_banner(line, "GATE-SLICES phase ")) // the one prefix (DaemonBanner.hpp)
                {
                    // A daemon that writes this prefix writes the one env name.
                    constexpr std::string_view marker = "KAARNE_TEST_ARGS=";
                    if (const auto at = line.find(marker); at != std::string_view::npos)
                    {
                        command_echo = true;
                        scan = line.substr(at + marker.size());
                    }
                }
                else
                {
                    std::size_t first_end = 0;
                    while (first_end < line.size() && !std::isspace(static_cast<unsigned char>(line[first_end])))
                    {
                        ++first_end;
                    }
                    std::string first = lowercase_ascii(std::string(line.substr(0, first_end)));
                    while (!first.empty() && (first.front() == '"' || first.front() == '\''))
                    {
                        first.erase(first.begin());
                    }
                    while (!first.empty() && (first.back() == '"' || first.back() == '\''))
                    {
                        first.pop_back();
                    }
                    command_echo = is_test_binary_name(first);
                }
                if (command_echo)
                {
                    if (auto token = first_filter_token_in(scan, ignorable); !token.empty())
                    {
                        return token;
                    }
                }
            }
            return {};
        }

        // Every gate_attestation row is born through here, so the
        // attesting session's lead gets one `attestation` wake event (subject =
        // the attested sha; best-effort, a failure never fails the attestation).
        [[nodiscard]] std::expected<std::string, Error> create_gate_attestation_and_wake(
            Storage::Database& db, const Storage::GateAttestationDraft& draft)
        {
            auto created = Storage::create_gate_attestation(db, draft);
            if (created)
            {
                Storage::wake_lead(db, draft.session_id, "attestation", draft.commit_sha,
                    "attestation " + *created + " scope=" + draft.scope + " by " + draft.session_id);
            }
            return created;
        }

        [[nodiscard]] GateAttestationDecision judge_and_record_gate_attestation(Storage::WriteQueue& write_queue, const GateAttestationRequest& req)
        {
            GateAttestationDecision decision;
            if (!req.summary)
            {
                decision.refusal = "no `[doctest] test cases:` line in the gate log — not a completed gate run";
                return decision;
            }
            const DoctestGateSummary& summary = *req.summary;
            if (summary.failed != 0)
            {
                decision.refusal = "red gate: " + std::to_string(summary.failed) + " failed — \"" + summary.line + "\"";
                return decision;
            }
            if (summary.total <= 0)
            {
                decision.refusal = "the gate ran 0 test cases — \"" + summary.line + "\"";
                return decision;
            }
            // A postgres run's log never attests, by any
            // path (the automatic one already skips a postgres job; this closes
            // a manual `build action=attest` of the same log). A log with no
            // postgres provenance/banner line is untouched.
            if (auto refusal = BuildStorage::postgres_gate_log_refusal(req.log_text))
            {
                decision.refusal = std::move(*refusal);
                return decision;
            }

            std::string filter = first_filter_token_in(req.command_line_evidence, req.selection_flags);
            if (filter.empty())
            {
                filter = find_gate_filter_option(req.log_text, req.selection_flags);
            }
            if (!filter.empty())
            {
                decision.refusal = "filtered run: the gate's command line carries the doctest filter option `" + filter +
                    "` — a filtered or partial run is not a full gate; run the whole suite (`build action=test`)";
                return decision;
            }

            if (req.enforce_count_watermark)
            {
                auto above = write_queue
                                 .submit([&](Storage::Database& db) {
                                     return Storage::list_gate_attestations_above_count(db, req.repo_id, summary.total);
                                 })
                                 .get();
                if (!above)
                {
                    decision.internal_error = above.error().message;
                    return decision;
                }
                const std::string commit_lower = lowercase_ascii(req.commit_sha);
                std::map<std::string, bool> lineage_cache; // commit -> is an ancestor of (or equal to) the log's commit
                for (const auto& row : *above)
                {
                    const std::string row_commit = lowercase_ascii(row.commit_sha);
                    bool in_lineage = row_commit == commit_lower; // the log commit's own attestations always count
                    if (!in_lineage)
                    {
                        if (auto cached = lineage_cache.find(row_commit); cached != lineage_cache.end())
                        {
                            in_lineage = cached->second;
                        }
                        else
                        {
                            // Not-an-ancestor and "git could not tell" (a
                            // commit this object store does not know) both
                            // leave the row out of the lineage.
                            auto ancestor = Orchestrator::commit_is_ancestor(req.working_dir, row_commit, commit_lower);
                            in_lineage = ancestor.has_value() && *ancestor;
                            lineage_cache.emplace(row_commit, in_lineage);
                        }
                    }
                    if (in_lineage)
                    {
                        decision.refusal = "case count went down: this log ran " + std::to_string(summary.total) +
                            " test cases, below attestation " + row.attestation_id + " (commit " +
                            row_commit.substr(0, std::min<std::size_t>(row_commit.size(), 12)) + ", " + row.source + ", " +
                            std::to_string(*row.cases_total) + " cases), " +
                            (row_commit == commit_lower ? "for this same commit" : "an ancestor of this commit") +
                            " — a filtered or partial run (-tc=, -sf=, a crash) is not a full gate. If tests were genuinely removed, "
                            "gate with `build action=test` instead (it records the new count itself)";
                        return decision;
                    }
                }
            }

            const Storage::GateAttestationDraft draft{
                .session_id = req.session_id,
                .commit_sha = req.commit_sha,
                .source = req.source,
                .log_path = req.log_path,
                .cases_total = summary.total,
                .cases_failed = 0,
                .repo_id = req.repo_id,
                .build_job_id = req.build_job_id,
                .scope = req.scope,
                .base_sha = req.base_sha,
            };
            auto created = write_queue.submit([&](Storage::Database& db) { return create_gate_attestation_and_wake(db, draft); }).get();
            if (!created)
            {
                decision.internal_error = created.error().message;
                return decision;
            }
            decision.attestation_id = *created;
            return decision;
        }

        // The
        // change row an attestation is born with. Beside every site that
        // writes a gate_attestation row (the daemon's `test`/`all` job, the
        // web job, `build action=attest`), the SAME (session, head sha) also
        // gets a 'gated' `change` row (ChangeStore); the guarded ff-only merge
        // (ToolsGit.cpp) flips it to 'landed'. When the attesting session's
        // role holds kRoleCapPrimaryMergeFfGated (a Verifier) its green gate
        // is also written as the task's agent review (ReviewStore, verdict
        // approve, attestation_id) -- the review that already existed, made a
        // row; an Implementer's attestation writes the change and no review.
        //
        // BEST-EFFORT: the attestation is already recorded when this runs, so
        // a failure here (git, the change table, the review) is logged and
        // reported in the returned note ("" = all written) and NEVER changes
        // the attestation's outcome. Git (branch, primary tip) runs bounded
        // and outside the write queue; the two writes are ONE queue job.
        struct GatedChangeRequest
        {
            std::string session_id;
            std::string head_sha;
            std::string attestation_id;
            std::string base_sha; // "" = resolve the primary checkout's HEAD now
            std::string origin_kind;
            std::string origin_id;
            std::optional<std::int64_t> repo_id;
            std::filesystem::path working_dir;
        };

        [[nodiscard]] std::string record_gated_change_best_effort(Storage::WriteQueue& write_queue, const GatedChangeRequest& req)
        {
            std::string branch;
            if (auto abbrev = Orchestrator::run_git_bounded(req.working_dir, {"rev-parse", "--abbrev-ref", "HEAD"}, 5000);
                abbrev && abbrev->first == 0)
            {
                std::string text = abbrev->second;
                while (!text.empty() && std::isspace(static_cast<unsigned char>(text.back())))
                {
                    text.pop_back();
                }
                if (!text.empty() && text != "HEAD" && text.find_first_of("\r\n") == std::string::npos)
                {
                    branch = std::move(text);
                }
            }
            std::string base = req.base_sha;
            if (base.empty())
            {
                if (auto primary = merge_admission_primary_checkout(); primary)
                {
                    if (auto tip = Orchestrator::resolve_commit(*primary, "HEAD"); tip && Storage::is_full_commit_sha(*tip))
                    {
                        base = *tip;
                    }
                }
            }
            const std::string task_id = req.origin_kind == "task" ? req.origin_id : std::string{};
            std::string review_note;
            std::string change_error;
            try
            {
                auto written = write_queue
                                   .submit([&](Storage::Database& db) -> std::expected<std::string, Error> {
                                       const Storage::ChangeGatedDraft draft{
                                           .session_id = req.session_id,
                                           .head_sha = req.head_sha,
                                           .base_sha = base,
                                           .attestation_id = req.attestation_id,
                                           .task_id = task_id,
                                           .repo_id = req.repo_id,
                                           .branch = branch,
                                       };
                                       auto change_id = Storage::upsert_gated_change(db, draft);
                                       if (!change_id)
                                       {
                                           return std::unexpected(change_id.error());
                                       }
                                       // The agent review: a Verifier's green gate, on the task, once per attestation.
                                       if (!task_id.empty())
                                       {
                                           auto session = Storage::get_agent_session(db, req.session_id);
                                           if (session && session->has_value())
                                           {
                                               auto authority = session_authority(db, **session);
                                               if (authority && authority->has_gate(Orchestrator::kRoleCapPrimaryMergeFfGated))
                                               {
                                                   if (!(*session)->author_id)
                                                   {
                                                       review_note = "no review: the Verifier session has no launching principal";
                                                   }
                                                   else if (auto review = Storage::add_review(
                                                                db, Storage::ReviewDraft{.subject_kind = "task",
                                                                        .subject_id = task_id,
                                                                        .reviewer_id = *(*session)->author_id,
                                                                        .session_id = req.session_id,
                                                                        .verdict = "approve",
                                                                        .attestation_id = req.attestation_id});
                                                            !review)
                                                   {
                                                       review_note = "review write failed: " + review.error().message;
                                                   }
                                               }
                                           }
                                       }
                                       return *change_id;
                                   })
                                   .get();
                if (!written)
                {
                    change_error = written.error().message;
                }
            }
            catch (const std::exception& error)
            {
                change_error = error.what();
            }
            if (!change_error.empty())
            {
                std::cerr << "Kaarne: gate attestation " << req.attestation_id << " recorded but its change row failed: " << change_error
                          << std::endl;
                return "change write failed: " + change_error;
            }
            if (!review_note.empty())
            {
                std::cerr << "Kaarne: gate attestation " << req.attestation_id << " recorded; " << review_note << std::endl;
            }
            return review_note;
        }

        // The
        // automatic half of gate attestation: a TOP-LEVEL `test`/`all` job
        // (both run the full suite) that ended `succeeded` records a
        // gate_attestation row for (ctx.session_id, ctx.head_sha), which
        // the kaarne-guard-git hook later requires before a Verifier's
        // `merge --ff-only` and REPORT-GATE requires before a Verifier's
        // outcome="done" stands. Skipped (returns the reason, never an
        // error — a job's own outcome is never changed by this) when: no
        // owning session (the bare operator has no attestation to own); no
        // resolvable head_sha; no parseable 0-failed doctest summary in the
        // job's own output (exit 0 alone is not proof a suite ran); or the
        // worktree's HEAD moved while the job ran (the tested tree may not
        // be head_sha's). Runs on the job thread — never touches
        // dispatch_mutex_ or AgentSessionRegistry; the one write goes
        // through write_queue->submit(...).get().
        //
        // The same function also records the
        // light tier. A top-level `test` job with scope quick|touched AND an
        // explicit base (ctx.lane_base) records ONE scope='lane' row
        // (base_sha = the base) through the same judgement; without a base it
        // records nothing ("skipped: no base ..."). It never records
        // scope='full'. `light` carries what only the scoped job knows: the
        // SUMMED summary of its steps and its own selection-flag tokens.
        struct LightJobEvidence
        {
            std::optional<DoctestGateSummary> summary;
            std::vector<std::string> selection_flags;
        };

        [[nodiscard]] std::string record_build_job_attestation(Storage::WriteQueue* write_queue, const BuildJobSpawnContext& ctx,
            const RunToCompletionResult& primary, const LightJobEvidence* light = nullptr)
        {
            const bool light_job = ctx.action == "test" && ctx.test_scope != TestScope::Kind::Full;
            if (!ctx.attempt_of.empty() || (ctx.action != "test" && ctx.action != "all") || primary.status != "succeeded")
            {
                return "not applicable";
            }
            // A postgres job never stands in for the SQLite merge gate.
            if (ctx.storage.postgres())
            {
                return std::string(BuildStorage::kNoPostgresAttestation);
            }
            if (ctx.session_id.empty())
            {
                return "skipped: no owning session";
            }
            if (!Storage::is_full_commit_sha(ctx.head_sha))
            {
                return "skipped: no resolvable head_sha";
            }
            if (light_job && !Storage::is_full_commit_sha(ctx.lane_base))
            {
                return "skipped: no base -- a lane row needs the lane tip (pass `base`)";
            }
            const auto summary = light_job && light != nullptr ? light->summary : find_doctest_summary_in_text(primary.full_log_text);
            if (!summary || summary->failed != 0 || summary->total <= 0)
            {
                return "skipped: no 0-failed `[doctest] test cases:` line in the job output";
            }
            auto head_now = Orchestrator::resolve_commit(ctx.working_dir, "HEAD");
            if (!head_now || lowercase_ascii(*head_now) != lowercase_ascii(ctx.head_sha))
            {
                return "skipped: worktree HEAD moved while the job ran";
            }
            // The judgement (summary, filtered-run detection, write) is the
            // SAME function `build action=attest` calls. `summary` is the
            // log's LAST line -- for a two-phase job the combined SUM of both
            // phases. The phase args are the command line this job itself ran
            // with; no count watermark (see judge_and_record_gate_attestation).
            GateAttestationRequest request;
            request.session_id = ctx.session_id;
            request.commit_sha = ctx.head_sha;
            request.source = "build_job";
            request.log_path = primary.log_path;
            request.build_job_id = ctx.job_id;
            request.repo_id = ctx.repo_id;
            request.working_dir = ctx.working_dir;
            request.summary = summary;
            request.log_text = primary.full_log_text;
            if (ctx.gate.has_value())
            {
                request.command_line_evidence = ctx.gate->concurrentArgs + " " + ctx.gate->exclusiveArgs;
            }
            request.enforce_count_watermark = false;
            if (light_job)
            {
                request.scope = "lane";
                request.base_sha = lowercase_ascii(ctx.lane_base);
                if (light != nullptr)
                {
                    request.selection_flags = light->selection_flags;
                }
            }
            const GateAttestationDecision decision = judge_and_record_gate_attestation(*write_queue, request);
            if (!decision.internal_error.empty())
            {
                std::cerr << "Kaarne: build job " << ctx.job_id << " succeeded but its gate attestation write failed: "
                          << decision.internal_error << std::endl;
                return "failed: " + decision.internal_error;
            }
            if (!decision.refusal.empty())
            {
                return "skipped: " + decision.refusal;
            }
            // The change row (+ a Verifier's review). Best-effort.
            // LANE-BRANCH DECISION: a lane attestation writes the 'gated'
            // change row (and a Verifier's approve review) exactly like a full
            // one, with base_sha = the LANE TIP instead of the primary tip: the
            // row records "this sha was gated against that base", which is what
            // a lane-gated task is; the lane Verifier's light gate IS its
            // approval for the lane merge. The row stays 'gated' (it is not
            // main-landed); the lane landing is what flips it.
            (void)record_gated_change_best_effort(*write_queue,
                GatedChangeRequest{.session_id = ctx.session_id,
                    .head_sha = ctx.head_sha,
                    .attestation_id = decision.attestation_id,
                    .base_sha = light_job ? request.base_sha : std::string{},
                    .origin_kind = ctx.origin_kind,
                    .origin_id = ctx.origin_id,
                    .repo_id = ctx.repo_id,
                    .working_dir = ctx.working_dir});
            return (light_job ? "attested scope=lane " : "attested ") + decision.attestation_id;
        }

        // ----------------------------------------------------------------------
        // The
        // hand-run BUILD ETIQUETTE line every worker session's own GATE
        // PROTOCOL has followed by hand until now ("tasklist ninja.exe < 2
        // and no kaarne_tests.exe, else wait 30 s"), enforced by the tool
        // itself: a `build` job queues (never refuses) while the machine is
        // busy per these SAME thresholds, re-checked every 30 s. Reuses the
        // process tracker (Orchestrator::enumerate_machine_processes())
        // -- no second, divergent process-liveness mechanism.
        // Deliberately split by what each action actually does: a `build`
        // (or the build phase of `all`) spawns ninja; a `test` (or the test
        // phase of `all`) spawns kaarne_tests.exe -- `configure` does
        // neither, so it never waits on this at all.
        // ----------------------------------------------------------------------

        // The one machine-wide
        // process read every etiquette check below goes through, so a test
        // can pin it (set_etiquette_machine_processes_for_test).
        std::mutex& etiquette_processes_override_mutex()
        {
            static std::mutex mutex;
            return mutex;
        }

        std::function<std::vector<Orchestrator::TrackedProcess>()>& etiquette_processes_override()
        {
            static std::function<std::vector<Orchestrator::TrackedProcess>()> snapshot;
            return snapshot;
        }

        [[nodiscard]] std::vector<Orchestrator::TrackedProcess> etiquette_machine_processes()
        {
            std::function<std::vector<Orchestrator::TrackedProcess>()> snapshot;
            {
                std::lock_guard<std::mutex> lock(etiquette_processes_override_mutex());
                snapshot = etiquette_processes_override();
            }
            return snapshot ? snapshot() : Orchestrator::enumerate_machine_processes();
        }

        // ------------------------------------------------------------------
        // The machine-load reading behind the third etiquette condition
        // (ToolsBuild.hpp, "ETIQUETTE-FOREIGN-CPU"). ONE process-wide monitor:
        // a background sampler (started on first use, never in a test that
        // installed set_machine_load_for_test) refreshes it every 5 s so the
        // 30 s hysteresis is measured even while nothing is waiting; a
        // check_build_etiquette / status call refreshes it when it is older
        // than 2 s. CPU % is the GetSystemTimes (/proc/stat) delta between
        // two refreshes; a refresh during which a ninja or the test binary
        // runs machine-wide counts as "not foreign" (that CPU is the build
        // tool's own and bounded by its own slots -- counting it would
        // serialise the lane's own builds behind its own gate phases).
        // ------------------------------------------------------------------
        struct ForeignLoadMonitor
        {
            std::mutex mutex;
            std::function<MachineLoad()> test_reading;
            // A test's stand-in for Platform::machine_cpu_times() (empty = the real read).
            std::function<std::optional<Platform::CpuTimes>()> cpu_times_override;
            std::chrono::milliseconds hysteresis_override{-1};
            SustainedLoadTracker tracker;
            std::optional<Platform::CpuTimes> previous_times;
            std::optional<int> cpu_pct;
            int node_processes = 0;
            std::optional<SustainedLoadTracker::Clock::time_point> last_refresh;
        };

        ForeignLoadMonitor& foreign_load_monitor()
        {
            static ForeignLoadMonitor monitor;
            return monitor;
        }

        [[nodiscard]] bool is_node_image(std::string_view image)
        {
            const std::string name = lowercase_ascii(std::filesystem::path(std::string(image)).filename().string());
            return name == "node.exe" || name == "node";
        }

        // The images of every machine process: the etiquette seam when a test installed one, else a cheap
        // (no command line, no per-process OpenProcess) table snapshot.
        [[nodiscard]] std::vector<std::string> foreign_load_process_images()
        {
            std::function<std::vector<Orchestrator::TrackedProcess>()> snapshot;
            {
                std::lock_guard<std::mutex> lock(etiquette_processes_override_mutex());
                snapshot = etiquette_processes_override();
            }
            std::vector<std::string> images;
            if (snapshot)
            {
                for (const auto& process : snapshot())
                {
                    images.push_back(process.image);
                }
                return images;
            }
            for (const auto& info : Platform::snapshot_processes(/*details=*/false))
            {
                images.push_back(info.image);
            }
            return images;
        }

        void refresh_foreign_load(bool force)
        {
            auto& monitor = foreign_load_monitor();
            const auto now = SustainedLoadTracker::Clock::now();
            std::function<MachineLoad()> reading;
            {
                std::lock_guard<std::mutex> lock(monitor.mutex);
                reading = monitor.test_reading;
                if (!reading && !monitor.cpu_times_override && !force && monitor.last_refresh && now - *monitor.last_refresh < std::chrono::seconds(2))
                {
                    return;
                }
            }
            if (reading)
            {
                const MachineLoad load = reading();
                std::lock_guard<std::mutex> lock(monitor.mutex);
                monitor.cpu_pct = load.cpu_pct;
                monitor.node_processes = load.node_processes;
                monitor.tracker.update(load.cpu_pct && *load.cpu_pct > kForeignLoadCpuPercent, now);
                monitor.last_refresh = now;
                return;
            }
            const std::string ninja_key = Orchestrator::image_rule_key(ninja_process_image_name());
            const std::string test_key = Orchestrator::image_rule_key(Orchestrator::gate_lock_test_image_name());
            int node_processes = 0;
            bool build_tool_load = false;
            for (const auto& image : foreign_load_process_images())
            {
                const std::string key = Orchestrator::image_rule_key(image);
                if (is_node_image(image))
                {
                    ++node_processes;
                }
                else if (key == ninja_key || key == test_key)
                {
                    build_tool_load = true;
                }
            }
            std::lock_guard<std::mutex> lock(monitor.mutex);
            const auto times = monitor.cpu_times_override ? monitor.cpu_times_override() : Platform::machine_cpu_times();
            // A failed read, or a total that did not advance, leaves NO
            // reading (nullopt) -- never the last one -- and the tracker sees "not high"; otherwise a failure right after a
            // high reading would keep cpu_sustained true forever and queue every build/test/all until a daemon restart.
            monitor.cpu_pct.reset();
            if (times && monitor.previous_times && times->total > monitor.previous_times->total)
            {
                const double d_total = static_cast<double>(times->total - monitor.previous_times->total);
                const double d_idle = static_cast<double>(times->idle - monitor.previous_times->idle);
                monitor.cpu_pct = std::clamp(static_cast<int>(std::lround(100.0 * (1.0 - d_idle / d_total))), 0, 100);
            }
            if (times)
            {
                monitor.previous_times = times;
            }
            monitor.node_processes = node_processes;
            monitor.tracker.update(monitor.cpu_pct && *monitor.cpu_pct > kForeignLoadCpuPercent && !build_tool_load, now);
            monitor.last_refresh = now;
        }

        // A test that scripts the CPU read drives every refresh itself; the background thread must not add samples.
        [[nodiscard]] bool foreign_load_sampler_suppressed()
        {
            auto& monitor = foreign_load_monitor();
            std::lock_guard<std::mutex> lock(monitor.mutex);
            return static_cast<bool>(monitor.cpu_times_override);
        }

        // Started once, on the first production read; joined at static destruction.
        struct ForeignLoadSampler
        {
            std::mutex mutex;
            std::condition_variable wake;
            bool stop = false;
            std::thread thread;
            ForeignLoadSampler()
            {
                thread = std::thread([this]() {
                    std::unique_lock<std::mutex> lock(mutex);
                    while (!stop)
                    {
                        lock.unlock();
                        if (!foreign_load_sampler_suppressed())
                        {
                            refresh_foreign_load(/*force=*/true);
                        }
                        lock.lock();
                        wake.wait_for(lock, std::chrono::seconds(5), [this]() { return stop; });
                    }
                });
            }
            ~ForeignLoadSampler()
            {
                {
                    std::lock_guard<std::mutex> lock(mutex);
                    stop = true;
                }
                wake.notify_all();
                if (thread.joinable())
                {
                    thread.join();
                }
            }
        };

        void ensure_foreign_load_sampler()
        {
            auto& monitor = foreign_load_monitor();
            {
                std::lock_guard<std::mutex> lock(monitor.mutex);
                if (monitor.test_reading)
                {
                    return;
                }
            }
            static ForeignLoadSampler sampler;
        }

        [[nodiscard]] int count_running_ninja_processes()
        {
            const std::string needle = Orchestrator::image_rule_key(ninja_process_image_name());
            int count = 0;
            for (const auto& process : etiquette_machine_processes())
            {
                if (Orchestrator::image_rule_key(process.image) == needle)
                {
                    ++count;
                }
            }
            return count;
        }

        // The first (pid, image basename == the configured test image,
        // gate_lock_test_image_name() -- same seam the gate-lock stale rule
        // already uses, so a test never has to fight the production
        // literal) TrackedProcess found, or nullopt if none is running
        // machine-wide right now. Excludes THIS process's own pid
        // unconditionally: kaarned's own image is never kaarne_tests.exe in
        // production (a daemon process is kaarne.exe, never its own test
        // binary), so this exclusion changes nothing observable there --
        // but this codebase's OWN test suite runs AS kaarne_tests.exe, so
        // without it, every doctest case that submits a `test`/`all` build
        // job through this same in-process tool handler would see ITSELF
        // as "a kaarne_tests.exe is already running" and queue forever
        // (gate_unify_test.cpp's own dead_pid()/reclaim_stale_gate_lock
        // tests already call this fact out: "this very binary is
        // kaarne_tests.exe").
        [[nodiscard]] std::optional<long long> find_running_test_process_pid()
        {
            const std::string needle = Orchestrator::image_rule_key(Orchestrator::gate_lock_test_image_name());
            const long long self_pid = Orchestrator::current_process_pid();
            for (const auto& process : etiquette_machine_processes())
            {
                if (process.pid == self_pid)
                {
                    continue;
                }
                if (Orchestrator::image_rule_key(process.image) == needle)
                {
                    return process.pid;
                }
            }
            return std::nullopt;
        }

        enum class EtiquetteBlock
        {
            None,
            NinjaBusy,
            TestRunning,
            // A browser-scope
            // webtest held back by a running test binary (its own wording).
            BrowserWaitsForTests,
            // load that does not come through the build tool.
            ForeignCpu,
            ForeignNode,
        };

        // The etiquette "action" of a browser-scope webtest job (the browser
        // bucket) -- never a real build_job.action, so no other job shape
        // can ever reach its branch in check_build_etiquette.
        constexpr std::string_view kBrowserWebtestEtiquetteAction = "webtest scope=browser";

        struct EtiquetteCheck
        {
            EtiquetteBlock block = EtiquetteBlock::None;
            int ninja_count = 0;
            std::optional<long long> test_pid;
            int cpu_pct = 0;        // ForeignCpu
            int node_processes = 0; // ForeignNode
        };

        // `action == "build"` (or the build phase of "all") checks ninja
        // first -- a compile phase that starts while >= 2 ninja.exe already
        // run machine-wide is exactly the etiquette's own "before any
        // build" line; `action == "test"` (or the test phase of "all")
        // checks for an already-running kaarne_tests.exe. Checked in THIS
        // order (ninja before kaarne_tests) for "all" so its own queueReason
        // always names whichever condition would block it FIRST -- the same
        // order its own two phases would actually run in.
        [[nodiscard]] EtiquetteCheck check_build_etiquette(std::string_view action)
        {
            EtiquetteCheck out;
            if (action == "build" || action == "all")
            {
                out.ninja_count = count_running_ninja_processes();
                if (out.ninja_count >= 2)
                {
                    out.block = EtiquetteBlock::NinjaBusy;
                    return out;
                }
            }
            if (action == "test" || action == "all")
            {
                if (const auto pid = find_running_test_process_pid())
                {
                    out.block = EtiquetteBlock::TestRunning;
                    out.test_pid = pid;
                    return out;
                }
            }
            // LAST, so the two build-tool
            // rules above keep naming themselves first: load that does not come
            // through the build tool. A queue wait with a reason, never a refusal.
            if (action == "build" || action == "test" || action == "all")
            {
                const MachineLoadStatus load = machine_load_status();
                if (load.node_flood)
                {
                    out.block = EtiquetteBlock::ForeignNode;
                    out.node_processes = load.node_processes;
                    return out;
                }
                if (load.cpu_sustained)
                {
                    out.block = EtiquetteBlock::ForeignCpu;
                    out.cpu_pct = load.cpu_pct.value_or(0);
                    return out;
                }
            }
            // The browser bucket:
            // a headless-browser run does not start while a test binary runs
            // anywhere on the machine (a full gate's concurrent or exclusive
            // phase, a scoped run, a hand-run case) -- the SAME
            // find_running_test_process_pid the `test` rule above uses.
            // ONE-WAY: nothing here (or anywhere) makes a running browser job
            // hold back a gate's phase.
            if (action == kBrowserWebtestEtiquetteAction)
            {
                if (const auto pid = find_running_test_process_pid())
                {
                    out.block = EtiquetteBlock::BrowserWaitsForTests;
                    out.test_pid = pid;
                    return out;
                }
            }
            return out;
        }

        // The job-thread
        // half of "either mechanism, one lock". Called by run_build_job_in_
        // background for a top-level test|all job AFTER it already holds its
        // BuildJobScheduler slot and BEFORE anything is spawned. The row
        // stays 'queued' the whole time (build_job_queue_reason reports why).
        // Loop, one iteration per gate_lock_poll_interval() (5 s):
        //   1. the row must still be 'queued' (a cancel from ANY process --
        //      the dashboard's /cancel route, a session stop -- closes the
        //      row out in the DB; that ends the wait here);
        //   2. ONE atomic create_directory of the gate dir -- success means
        //      we own it; owner.txt names this job + this process's pid;
        //   3. busy -> the manual stale rule (owner pid dead AND no
        //      kaarne_tests.exe) may reclaim it, then one immediate retry;
        //   4. otherwise a timed wait on this job's GateWaiter (woken early
        //      by cancel_gate_waiter / shutdown) -- never a spin.
        // After a successful mkdir the waiter is COMMITTED (a cancel that
        // raced in first wins: the fresh dir is given back, nothing spawns)
        // and the row is re-read once more. Acquired = `hold` now owns the
        // gate; Abandoned = the caller releases its slot, spawns nothing and
        // leaves the row as the canceller/shutdown left it; Unavailable =
        // the dir could not be CREATED at all (bad path, no permission) on
        // kGateUnavailableTicks consecutive ticks while nobody holds it --
        // fail CLOSED (the job fails with the reason), never run unlocked and
        // never wait forever with no visible reason.
        // NEVER touches dispatch_mutex_ or AgentSessionRegistry; the row
        // reads go through write_queue->submit(...).get() like every other
        // job-thread DB access in this file.
        enum class GateWaitOutcome
        {
            Acquired,
            Abandoned,
            Unavailable,
        };
        constexpr int kGateUnavailableTicks = 3;

        // What an exclusive step must wait out before it may run: a live
        // concurrent-phase slot (another session's reader) or a foreign
        // kaarne_tests.exe (one holding no slot: hand-run, another daemon).
        // "" = nothing to drain. Shared by drain_concurrent_phases (the
        // phased full gate, lock-then-drain) and wait_for_gate_lock's
        // drain-first mode (scope=cases, touched-exclusive).
        [[nodiscard]] std::string concurrent_drain_blocker(const BuildJobSpawnContext& ctx)
        {
            if (const auto slots = Orchestrator::list_gate_slots(Orchestrator::gate_slot_dir(ctx.gate_lock_dir), /*prune=*/true); !slots.empty())
            {
                return std::to_string(slots.size()) + " concurrent phase(s) still running (first: " + cap_log_line(slots.front().owner, 256) + ")";
            }
            if (const auto pid = find_running_test_process_pid())
            {
                return "a " + Orchestrator::gate_lock_test_image_name() + " (pid " + std::to_string(*pid) + ") is still running";
            }
            return {};
        }

        // DRAIN FIRST: a short
        // exclusive step (scope=cases, touched-exclusive) that cannot start
        // yet owns no gate lock. At the head of the queue it waits on its
        // (priority) ticket while `blocker()` names something to drain --
        // the ticket alone already keeps new readers out
        // (gate_reader_block_reason) and keeps every younger waiter behind
        // it -- and takes the lock only once the drain is clear; then it
        // counts once more under the lock (the lock-then-count order) and
        // gives the lock back, ticket kept, if a reader slipped in.
        // `on_wait(detail)` publishes each new blocker text.
        // The STALLED-JOB rule, run by every gate
        // waiter (concurrent-slot wait, lock wait) at most once per poll
        // interval. It frees a daemon job's lock whose holder thread stopped
        // making progress, whether its host process is alive or not: the
        // owner.txt names a daemon job, has not been rewritten for the bound
        // (300 s; the job thread rewrites it at every child spawn and exit),
        // that job's row is still 'running', its last child (os_pid) is gone
        // (os_process_is_alive: a reused pid reads alive, so this only ever
        // errs towards waiting), no concurrent-phase slot is held and no test
        // binary runs anywhere (a live rerun child or a draining exclusive
        // phase keeps the lock). Then the row is finished failed
        // (host-job-stalled; read + write in one writer job) and the lock
        // removed if owner.txt still names that job. True = freed.
        // PID-ONLY, on purpose: build_job records os_pid + image_path and no
        // process start token (BuildJobStore.cpp stop_build_job_by_pid says
        // the same), and adding one is a schema change. A pid-only liveness
        // test can only be wrong towards "alive" (a reused pid, or an
        // unknown/denied OpenProcess, reads alive), and "alive" means NO
        // reclaim -- the lock then waits for `build cancel` or the owner.
        // An image check would only turn some of those "alive" answers into
        // "dead", i.e. widen the reclaim, so it is deliberately not added.
        // Only a dead pid together with every other condition above frees it.
        [[nodiscard]] bool reclaim_stalled_job_gate_lock(Storage::WriteQueue* write_queue, const std::filesystem::path& gate_dir)
        {
            const auto owner = Orchestrator::read_gate_lock_owner(gate_dir);
            constexpr std::string_view kPrefix = "daemon job ";
            if (!owner || !Orchestrator::is_daemon_gate_lock_owner(*owner) || !owner->starts_with(kPrefix))
            {
                return false;
            }
            const auto id_end = owner->find(' ', kPrefix.size());
            const std::string job_id = owner->substr(kPrefix.size(), id_end == std::string::npos ? std::string::npos : id_end - kPrefix.size());
            if (job_id.empty())
            {
                return false;
            }
            std::error_code time_ec;
            const auto written = std::filesystem::last_write_time(gate_dir / "owner.txt", time_ec);
            if (time_ec)
            {
                return false;
            }
            const long long configured = stall_seams().stalled_lock_ms.load();
            const auto bound = configured > 0 ? std::chrono::milliseconds(configured) : std::chrono::milliseconds(300000);
            const auto age = std::chrono::duration_cast<std::chrono::milliseconds>(std::filesystem::file_time_type::clock::now() - written);
            if (age < bound)
            {
                return false;
            }
            auto row = write_queue->submit([&job_id](Storage::Database& db) { return Storage::get_build_job(db, job_id); }).get();
            if (!row || !row->has_value() || (*row)->status != "running" || !(*row)->os_pid.has_value() ||
                Orchestrator::os_process_is_alive(*(*row)->os_pid))
            {
                return false;
            }
            if (!Orchestrator::list_gate_slots(Orchestrator::gate_slot_dir(gate_dir), /*prune=*/true).empty() || find_running_test_process_pid())
            {
                return false;
            }
            if (Orchestrator::read_gate_lock_owner(gate_dir) != owner)
            {
                return false; // rewritten meanwhile: the holder moved
            }
            const long long dead_pid = *(*row)->os_pid;
            const nlohmann::json summary{{"reason", "host-job-stalled"},
                {"detail", "the job held the gate lock with its last child (pid " + std::to_string(dead_pid) + ") gone and owner.txt unchanged for " +
                        std::to_string(age.count() / 1000) + " s; a gate waiter failed the row and freed the lock"}};
            const auto closed = write_queue
                                    ->submit([&](Storage::Database& db) -> std::expected<bool, Error> {
                                        auto current = Storage::get_build_job(db, job_id);
                                        if (!current || !current->has_value() || (*current)->status != "running")
                                        {
                                            return false;
                                        }
                                        auto finished = Storage::finish_build_job(db, job_id, "failed", std::nullopt, row_summary_dump(summary));
                                        if (!finished)
                                        {
                                            return std::unexpected(finished.error());
                                        }
                                        return true;
                                    })
                                    .get();
            if (!closed.has_value() || !*closed)
            {
                return false;
            }
            const bool released = Orchestrator::release_gate_lock_if_owned(gate_dir, job_id);
            const std::string line = "gate-lock stalled-job reclaim: build job " + job_id + " row failed (host-job-stalled), last child pid " +
                std::to_string(dead_pid) + " gone, owner.txt unchanged " + std::to_string(age.count() / 1000) + " s, lock " +
                (released ? "removed" : "not removed (owner changed)") + " dir=" + kaarne::utf8_string(gate_dir) + " checkerPid=" +
                std::to_string(Orchestrator::current_process_pid());
            std::cerr << "Kaarne: " << line << std::endl;
            kaarne::append_server_log_line(line);
            return released;
        }

        struct GateDrainFirst
        {
            std::function<std::string()> blocker;
            std::function<void(const std::string&)> on_wait;
        };

        // A phased job
        // waits for the lock only for its EXCLUSIVE phase, after its
        // concurrent phase already ran: its row is 'running' by then
        // (`expected_status`), a cancel shows up as `job_entry`'s flag (this
        // process) or the row leaving 'running' (another process), and the
        // lock owner names the phase (`lock_phase`). `drain_first` (non-null)
        // -- see GateDrainFirst: Acquired then also means "drained".
        [[nodiscard]] GateWaitOutcome wait_for_gate_lock(Storage::WriteQueue* write_queue, const BuildJobSpawnContext& ctx, GateLockHold& hold,
            std::string_view expected_status = "queued", const std::shared_ptr<Orchestrator::BuildJobRegistry::Entry>& job_entry = nullptr,
            std::string_view lock_phase = {}, const GateDrainFirst* drain_first = nullptr)
        {
            auto& registry = Orchestrator::BuildJobRegistry::instance();
            const auto waiter = registry.register_gate_waiter(ctx.job_id);
            struct WaiterGuard
            {
                const std::string& job_id;
                const std::shared_ptr<Orchestrator::BuildJobRegistry::GateWaiter>& waiter;
                ~WaiterGuard() { Orchestrator::BuildJobRegistry::instance().unregister_gate_waiter(job_id, waiter); }
            } waiter_guard{ctx.job_id, waiter};

            auto row_still_queued = [&]() {
                if (job_entry && job_entry->cancel_requested.load())
                {
                    return false;
                }
                auto row = write_queue->submit([&](Storage::Database& db) { return Storage::get_build_job(db, ctx.job_id); }).get();
                return row.has_value() && row->has_value() && (*row)->status == expected_status;
            };

            // No ticket, no lock. The caller
            // normally registered this job's ticket already (before the
            // etiquette wait); a defensive fallback keeps the invariant for
            // any other caller.
            std::unique_ptr<Orchestrator::GateTicketHold> fallback_ticket;
            Orchestrator::GateTicketHold* ticket = ctx.gate_ticket;
            if (ticket == nullptr)
            {
                fallback_ticket = std::make_unique<Orchestrator::GateTicketHold>(Orchestrator::gate_ticket_dir(ctx.gate_lock_dir),
                    Orchestrator::gate_ticket_key_now(),
                    Orchestrator::format_daemon_gate_ticket_owner(ctx.job_id, ctx.session_id, ctx.action, Orchestrator::utc_now_iso_millis()));
                ticket = fallback_ticket.get();
            }

            bool announced_wait = false;
            bool announced_next = false;
            int unavailable_ticks = 0;
            std::string last_drain_detail;
            std::optional<std::chrono::steady_clock::time_point> last_stalled_check;
            std::optional<std::chrono::steady_clock::time_point> last_row_check;
            for (;;)
            {
                // The row re-read keeps the 5 s cadence (a DB round trip);
                // only the cheap ticket listing runs at the faster head/
                // waiter cadence below.
                if (job_entry && job_entry->cancel_requested.load())
                {
                    return GateWaitOutcome::Abandoned; // A phased job cancelled between its phases
                }
                const auto tick_now = std::chrono::steady_clock::now();
                if (!last_row_check || tick_now - *last_row_check >= registry.gate_lock_poll_interval())
                {
                    if (!row_still_queued())
                    {
                        return GateWaitOutcome::Abandoned;
                    }
                    last_row_check = tick_now;
                }
                const bool ticket_ok = ticket->ensure();
                const auto tickets = Orchestrator::list_gate_tickets(ticket->dir(), /*prune=*/true, ticket->path());
                const int position = ticket_ok ? Orchestrator::gate_ticket_position(tickets, ticket->path()) : 0;
                if (position != 1)
                {
                    std::error_code exists_ec;
                    if (!ticket_ok && !std::filesystem::exists(ctx.gate_lock_dir, exists_ec))
                    {
                        // Neither the ticket nor (so) the lock can be created.
                        if (++unavailable_ticks >= kGateUnavailableTicks)
                        {
                            return GateWaitOutcome::Unavailable;
                        }
                    }
                    if (!announced_wait && ticket_ok)
                    {
                        announced_wait = true;
                        std::cerr << "Kaarne: build job " << ctx.job_id << " queued for gate lock " << kaarne::utf8_string(ctx.gate_lock_dir)
                                  << " at machine-wide ticket position " << position << " of " << tickets.size()
                                  << " (head: " << (tickets.empty() ? std::string("-") : tickets.front().owner) << ")" << std::endl;
                    }
                    if (!registry.wait_gate_tick(waiter, Orchestrator::gate_waiter_poll_interval()))
                    {
                        return GateWaitOutcome::Abandoned;
                    }
                    continue;
                }
                // drain first, while the lock is free. A held
                // lock is waited out below exactly as before (its holder's
                // own test binary is not this job's to drain).
                if (drain_first != nullptr)
                {
                    std::error_code lock_ec;
                    std::string blocked;
                    if (!std::filesystem::exists(ctx.gate_lock_dir, lock_ec) && !lock_ec)
                    {
                        blocked = drain_first->blocker();
                    }
                    if (!blocked.empty())
                    {
                        if (blocked != last_drain_detail)
                        {
                            last_drain_detail = blocked;
                            drain_first->on_wait(blocked);
                            std::cerr << "Kaarne: build job " << ctx.job_id
                                      << " is head of the machine-wide gate queue and owns no gate lock yet, draining first: " << blocked << std::endl;
                        }
                        if (!registry.wait_gate_tick(waiter, Orchestrator::gate_head_poll_interval()))
                        {
                            return GateWaitOutcome::Abandoned;
                        }
                        continue;
                    }
                }
                bool acquired = false;
                for (int attempt = 0; attempt < 2 && !acquired; ++attempt)
                {
                    acquired = Orchestrator::try_create_gate_lock(
                        ctx.gate_lock_dir,
                        Orchestrator::format_daemon_gate_lock_owner(ctx.job_id, ctx.session_id, Orchestrator::current_process_pid(), lock_phase));
                    if (acquired)
                    {
                        break;
                    }
                    Orchestrator::GateLockReclaimInfo reclaim_info;
                    const auto stale = Orchestrator::reclaim_stale_gate_lock(ctx.gate_lock_dir, Orchestrator::gate_lock_test_image_name(), &reclaim_info);
                    if (stale != Orchestrator::GateLockStaleCheck::Reclaimed)
                    {
                        // A live host whose job thread stalled.
                        const auto check_now = std::chrono::steady_clock::now();
                        if (!last_stalled_check || check_now - *last_stalled_check >= registry.gate_lock_poll_interval())
                        {
                            last_stalled_check = check_now;
                            if (reclaim_stalled_job_gate_lock(write_queue, ctx.gate_lock_dir))
                            {
                                continue;
                            }
                        }
                        break;
                    }
                    std::cerr << "Kaarne: build job " << ctx.job_id << " reclaimed a stale gate lock " << kaarne::utf8_string(ctx.gate_lock_dir)
                              << " (" << reclaim_info.message << ")" << std::endl;
                }
                if (acquired)
                {
                    hold.dir = ctx.gate_lock_dir;
                    hold.job_id = ctx.job_id;
                    hold.session_id = ctx.session_id;
                    hold.phase = std::string(lock_phase);
                    hold.held = true;
                    if (drain_first != nullptr)
                    {
                        // Lock, THEN count (the reader takes its slot, THEN
                        // re-checks): a reader or a hand-run binary that got
                        // in between the clear count above and the mkdir is
                        // seen here -- give the lock back, keep the ticket.
                        if (std::string late = drain_first->blocker(); !late.empty())
                        {
                            hold.release();
                            std::cerr << "Kaarne: build job " << ctx.job_id << " gave the gate lock back (still draining): " << late << std::endl;
                            if (late != last_drain_detail)
                            {
                                last_drain_detail = late;
                                drain_first->on_wait(late);
                            }
                            if (!registry.wait_gate_tick(waiter, Orchestrator::gate_head_poll_interval()))
                            {
                                return GateWaitOutcome::Abandoned;
                            }
                            continue;
                        }
                    }
                    if (!registry.commit_gate_waiter(waiter) || !row_still_queued())
                    {
                        hold.release();
                        return GateWaitOutcome::Abandoned;
                    }
                    // A reclaim (by this job or any other
                    // process) no job has reported yet goes into this job's
                    // log; claimed only under the lock, so one claimer.
                    hold.log_note = Orchestrator::claim_unreported_gate_lock_reclaim(ctx.gate_lock_dir, ctx.job_id).value_or("");
                    // Lock first, THEN drop the ticket: the next waiter can
                    // only become head once the lock is already ours.
                    ticket->release();
                    return GateWaitOutcome::Acquired;
                }
                std::error_code exists_ec;
                if (!std::filesystem::exists(ctx.gate_lock_dir, exists_ec))
                {
                    // Not held by anyone, yet our mkdir failed.
                    if (++unavailable_ticks >= kGateUnavailableTicks)
                    {
                        return GateWaitOutcome::Unavailable;
                    }
                }
                else
                {
                    unavailable_ticks = 0;
                    if (!announced_next)
                    {
                        // GATE-FIFO: the head of the machine-
                        // wide queue, waiting only on the current holder.
                        announced_next = true;
                        const std::string holder = Orchestrator::read_gate_lock_owner(ctx.gate_lock_dir).value_or("(no owner.txt yet)");
                        std::cerr << "Kaarne: build job " << ctx.job_id << " is next: head of the machine-wide gate queue, waiting on gate lock "
                                  << kaarne::utf8_string(ctx.gate_lock_dir) << " held by: " << holder << std::endl;
                        notify_build_job_owner(ctx.notify, ctx.job_id,
                            build_job_notification_prefix(ctx.job_id) + "next exit=- log= | action=" + ctx.action +
                                " you are next: head of the machine-wide gate queue, waiting on the gate lock held by " + cap_log_line(holder, 512));
                    }
                }
                if (!announced_wait)
                {
                    announced_wait = true;
                    std::cerr << "Kaarne: build job " << ctx.job_id << " queued behind gate lock " << kaarne::utf8_string(ctx.gate_lock_dir)
                              << " held by: " << Orchestrator::read_gate_lock_owner(ctx.gate_lock_dir).value_or("(no owner.txt yet)")
                              << " -- head of the ticket queue, re-checking every " << Orchestrator::gate_head_poll_interval().count() << "ms"
                              << std::endl;
                }
                if (!registry.wait_gate_tick(waiter, Orchestrator::gate_head_poll_interval()))
                {
                    return GateWaitOutcome::Abandoned;
                }
            }
        }

        // The
        // machine-wide BUILD ETIQUETTE wait, same shape as wait_for_gate_
        // lock just above (a cancellable, timed re-check loop against a
        // still-'queued' row) but against check_build_etiquette's own
        // ninja/kaarne_tests.exe thresholds instead of a lock DIRECTORY --
        // there is no "create" step here, only "is it clear yet". Reuses
        // BuildJobRegistry's GateWaiter plumbing (register_gate_waiter/
        // wait_gate_tick/commit_gate_waiter/cancel_gate_waiter) verbatim for
        // the SAME job_id -- safe because this always runs to completion
        // (registering, then unregistering via WaiterGuard) strictly BEFORE
        // run_build_job_in_background's own wait_for_gate_lock call below
        // ever registers a SECOND waiter under that same key; the two never
        // coexist for one job_id. `Unavailable` is never returned (unlike
        // wait_for_gate_lock's own outcome) -- there is nothing here that
        // can fail to "be created"; the caller only ever sees Acquired
        // (etiquette clear -- proceed) or Abandoned (cancelled, or the row
        // is no longer 'queued'). The interval itself is build_etiquette_
        // poll_interval() (ToolsBuild.hpp) -- 30 s in production,
        // test-overridable, same convention as BuildJobRegistry's own
        // gate_lock_poll_interval().
        // `expected_status`/`job_entry` as in wait_for_gate_lock
        // (a job whose `web` phase already ran waits with its row 'running').
        [[nodiscard]] GateWaitOutcome wait_for_build_etiquette(Storage::WriteQueue* write_queue, const BuildJobSpawnContext& ctx,
            std::string_view etiquette_action = {}, std::string_view expected_status = "queued",
            const std::shared_ptr<Orchestrator::BuildJobRegistry::Entry>& job_entry = nullptr)
        {
            auto& registry = Orchestrator::BuildJobRegistry::instance();
            const auto waiter = registry.register_gate_waiter(ctx.job_id);
            struct WaiterGuard
            {
                const std::string& job_id;
                const std::shared_ptr<Orchestrator::BuildJobRegistry::GateWaiter>& waiter;
                ~WaiterGuard() { Orchestrator::BuildJobRegistry::instance().unregister_gate_waiter(job_id, waiter); }
            } waiter_guard{ctx.job_id, waiter};

            auto row_still_queued = [&]() {
                if (job_entry && job_entry->cancel_requested.load())
                {
                    return false;
                }
                auto row = write_queue->submit([&](Storage::Database& db) { return Storage::get_build_job(db, ctx.job_id); }).get();
                return row.has_value() && row->has_value() && (*row)->status == expected_status;
            };

            bool announced_wait = false;
            for (;;)
            {
                if (!row_still_queued())
                {
                    return GateWaitOutcome::Abandoned;
                }
                if (ctx.gate_ticket != nullptr)
                {
                    (void)ctx.gate_ticket->ensure(); // GATE-FIFO heartbeat while the etiquette holds it back
                }
                const EtiquetteCheck check = check_build_etiquette(etiquette_action.empty() ? std::string_view(ctx.action) : etiquette_action);
                if (check.block == EtiquetteBlock::None)
                {
                    if (!registry.commit_gate_waiter(waiter) || !row_still_queued())
                    {
                        return GateWaitOutcome::Abandoned;
                    }
                    return GateWaitOutcome::Acquired;
                }
                // A ticketed job re-checks at
                // the gate cadence, not the 30 s etiquette one: while it
                // waits here it may already be the head of the machine-wide
                // queue, and every second it sleeps past "clear" the lock
                // sits free.
                auto poll_interval = build_etiquette_poll_interval();
                if (ctx.gate_ticket != nullptr)
                {
                    poll_interval = std::min(poll_interval, Orchestrator::BuildJobRegistry::instance().gate_lock_poll_interval());
                }
                if (!announced_wait)
                {
                    announced_wait = true;
                    if (check.block == EtiquetteBlock::NinjaBusy)
                    {
                        std::cerr << "Kaarne: build job " << ctx.job_id << " queued: BUILD ETIQUETTE -- " << check.ninja_count << " "
                                  << ninja_process_image_name() << " running machine-wide (>= 2) -- re-checking every " << poll_interval.count()
                                  << "ms" << std::endl;
                    }
                    else if (check.block == EtiquetteBlock::ForeignCpu || check.block == EtiquetteBlock::ForeignNode)
                    {
                        std::cerr << "Kaarne: build job " << ctx.job_id << " queued: "
                                  << (check.block == EtiquetteBlock::ForeignCpu ? foreign_cpu_etiquette_reason(check.cpu_pct)
                                                                                : foreign_node_etiquette_reason(check.node_processes))
                                  << " -- re-checking every " << poll_interval.count() << "ms" << std::endl;
                    }
                    else if (check.block == EtiquetteBlock::BrowserWaitsForTests)
                    {
                        std::cerr << "Kaarne: build job " << ctx.job_id << " queued: " << browser_webtest_etiquette_reason(check.test_pid.value_or(0))
                                  << " -- re-checking every " << poll_interval.count() << "ms" << std::endl;
                    }
                    else
                    {
                        std::cerr << "Kaarne: build job " << ctx.job_id << " queued: BUILD ETIQUETTE -- " << Orchestrator::gate_lock_test_image_name()
                                  << " already running (pid " << check.test_pid.value_or(0) << ") -- re-checking every " << poll_interval.count()
                                  << "ms" << std::endl;
                    }
                }
                if (!registry.wait_gate_tick(waiter, poll_interval))
                {
                    return GateWaitOutcome::Abandoned;
                }
            }
        }

        // ==================================================================
        // The PHASED
        // gate. A top-level `test` job whose gate block names both
        // concurrentArgs and exclusiveArgs (BuildProfileGate::phased) runs
        // the launcher's test step twice on ONE build_job row and ONE log:
        //
        //   1. CONCURRENT phase (KAARNE_TEST_ARGS=concurrentArgs): no gate
        //      lock and no "no other kaarne_tests.exe" etiquette -- instead a
        //      machine-wide concurrent-phase SLOT (BuildJobRegistry.hpp's
        //      gate_slot_dir; test_concurrency_concurrent, default 4), taken
        //      only while nobody holds or queues for the gate lock (readers
        //      yield to writers). The row stays 'queued' until it spawns.
        //   2. EXCLUSIVE phase (KAARNE_TEST_ARGS=exclusiveArgs): the GATE-FIFO
        //      ticket (key = the row's own queued_at, phase=exclusive) ->
        //      the gate lock (owner.txt phase=exclusive) -> DRAIN (no live
        //      slot, no foreign kaarne_tests.exe) -> run -> the ordinary
        //      single-red rerun chain, still under the lock -> release.
        //      Skipped (lock never taken) when phase 1 was cancelled,
        //      crashed, printed no summary, hit the watchdog or already
        //      reached maxRedsBeforeStop reds. (Under a non-default
        //      storage override only cancel / a crash reason / an
        //      unavailable lock skip it -- the red conditions do not.)
        //
        // The row goes 'running' at phase 1's spawn and is finished once,
        // after phase 2, with summary.phases[] (one record per phase). The
        // log ends with a labelled combined `[doctest] test cases:` line --
        // only when BOTH phases printed one -- so every "last summary line"
        // reader (attestation, a human) sees the whole suite.
        // Attestation needs every phase green. One BuildJobRegistry entry
        // spans both phases (cancel between phases = its flag). NEVER
        // touches dispatch_mutex_ or AgentSessionRegistry; every DB access is
        // write_queue->submit(...).get() from this job thread.
        // ==================================================================

        struct GatePhaseRecord
        {
            std::string name;
            std::string started_at;
            std::string finished_at;
            double duration_sec = 0.0;
            std::optional<int> exit_code;
            std::string status; // succeeded | failed | cancelled | skipped
            std::string reason;
            GateSummary summary;
            // The `web` phase's node totals (webSummary);
            // null on every doctest phase, so their records are unchanged.
            nlohmann::json web_summary;
            // A scoped job's step: seconds spent waiting for its
            // slot / gate lock (+ drain) before it ran. Set only by
            // run_scoped_test_job; unset = no queueWaitSec/runSec keys, so a
            // full gate's records are unchanged.
            std::optional<double> queue_wait_sec;
            // The first watchdog line the step printed (profile
            // gate.watchdogRegex), capped; empty = none. Deliberately NOT in
            // `reason`: reason drives the linger/skip logic.
            std::string watchdog;
            // The step's tree commit record
            // (RunToCompletionResult::memory); null = the step spawned nothing
            // (skipped, failed before its spawn): no `memory` key.
            nlohmann::json memory;
            // The step's summary.memoryLimit object when its
            // memory limit was hit (null otherwise); on the phase as memoryLimit.
            nlohmann::json memory_limit_hit;
        };

        // Copies one step's commit record onto its phase.
        void record_step_memory(GatePhaseRecord& record, const RunToCompletionResult& run)
        {
            record.memory = run.memory;
            record.memory_limit_hit = run.memory_limit_hit;
        }

        [[nodiscard]] nlohmann::json gate_phase_records_json(const std::vector<GatePhaseRecord>& records)
        {
            nlohmann::json out = nlohmann::json::array();
            for (const auto& record : records)
            {
                nlohmann::json summary = nullptr;
                if (record.summary.matched)
                {
                    summary = nlohmann::json{
                        {"total", record.summary.total},
                        {"passed", record.summary.passed},
                        {"failed", record.summary.failed},
                        {"skipped", record.summary.skipped},
                    };
                }
                nlohmann::json entry{
                    {"name", record.name},
                    {"status", record.status},
                    {"startedAt", record.started_at.empty() ? nlohmann::json(nullptr) : nlohmann::json(record.started_at)},
                    {"finishedAt", record.finished_at.empty() ? nlohmann::json(nullptr) : nlohmann::json(record.finished_at)},
                    {"durationSec", std::round(record.duration_sec * 10.0) / 10.0},
                    {"exitCode", record.exit_code.has_value() ? nlohmann::json(*record.exit_code) : nlohmann::json(nullptr)},
                    {"summary", summary},
                };
                if (!record.reason.empty())
                {
                    entry["reason"] = record.reason;
                }
                if (record.web_summary.is_object())
                {
                    entry["webSummary"] = record.web_summary;
                }
                if (record.queue_wait_sec.has_value())
                {
                    entry["queueWaitSec"] = std::round(*record.queue_wait_sec * 10.0) / 10.0;
                    entry["runSec"] = std::round(record.duration_sec * 10.0) / 10.0;
                }
                if (!record.watchdog.empty())
                {
                    entry["watchdog"] = record.watchdog;
                }
                if (record.memory.is_object())
                {
                    entry["memory"] = record.memory;
                }
                if (record.memory_limit_hit.is_object())
                {
                    entry["memoryLimit"] = record.memory_limit_hit;
                }
                out.push_back(std::move(entry));
            }
            return out;
        }

        // A multi-step job's summary.memory: the highest peaks
        // over its measured steps (each step's own record is on its phase), so
        // every job carries one; {"supported": false} when no step was measured.
        // A step's memoryLimit hit, if any, becomes summary.memoryLimit.
        void add_memory_summary(nlohmann::json& summary_json, const std::vector<GatePhaseRecord>& records)
        {
            nlohmann::json memory{{"supported", false}};
            nlohmann::json memory_limit_hit;
            for (const auto& record : records)
            {
                if (!memory_limit_hit.is_object() && record.memory_limit_hit.is_object())
                {
                    memory_limit_hit = record.memory_limit_hit;
                }
                if (!record.memory.is_object() || !record.memory.value("supported", false))
                {
                    continue;
                }
                if (!memory.value("supported", false))
                {
                    memory = nlohmann::json{{"supported", true}, {"peakProcessCommitMb", 0}, {"peakJobCommitMb", 0}};
                }
                for (const char* key : {"peakProcessCommitMb", "peakJobCommitMb"})
                {
                    memory[key] = std::max(memory[key].get<long long>(), record.memory.value(key, 0LL));
                }
            }
            summary_json["memory"] = memory;
            if (memory_limit_hit.is_object())
            {
                summary_json["memoryLimit"] = memory_limit_hit;
            }
        }

        // summary_json["watchdog"] = {step, line}: the first phase that
        // recorded a watchdog line. Absent (key not written) when none did.
        void add_watchdog_summary(nlohmann::json& summary_json, const std::vector<GatePhaseRecord>& records)
        {
            for (const auto& record : records)
            {
                if (!record.watchdog.empty())
                {
                    summary_json["watchdog"] = nlohmann::json{{"step", record.name}, {"line", record.watchdog}};
                    return;
                }
            }
        }

        void publish_gate_phase(const std::string& job_id, const std::string& current, const std::string& detail,
            const std::vector<GatePhaseRecord>& records)
        {
            Orchestrator::BuildJobRegistry::instance().set_job_phase(
                job_id, Orchestrator::BuildJobRegistry::JobPhaseState{
                            .current = current,
                            .detail = detail,
                            .phases_json = gate_phase_records_json(records).dump(),
                        });
        }

        // A queued phased job's wait for a concurrent-phase slot. Same
        // shape as wait_for_gate_lock (a GateWaiter woken early by a cancel
        // or shutdown; the row re-read every gate_lock_poll_interval()), but
        // the thing acquired is a slot, and only while the gate is free.
        // After a `web` phase the row is already 'running' and the
        // job-wide registry entry exists -- `expected_status` "running" plus
        // that entry's cancel flag (wait_for_gate_lock's own convention); the
        // defaults are the behaviour without a web phase.
        [[nodiscard]] GateWaitOutcome wait_for_concurrent_slot(Storage::WriteQueue* write_queue, const BuildJobSpawnContext& ctx,
            Orchestrator::GateSlotHold& slot, const std::vector<GatePhaseRecord>& records, std::string_view expected_status = "queued",
            const std::shared_ptr<Orchestrator::BuildJobRegistry::Entry>& job_entry = nullptr, Orchestrator::GateTicketHold* reader_ticket = nullptr)
        {
            // A scoped job's FIFO reader ticket (null = the unchanged
            // rule: every live ticket blocks), heartbeated on every check.
            auto reader_block_reason = [&]() {
                if (reader_ticket == nullptr)
                {
                    return Orchestrator::gate_reader_block_reason(ctx.gate_lock_dir);
                }
                (void)reader_ticket->ensure();
                return Orchestrator::gate_reader_block_reason(ctx.gate_lock_dir, reader_ticket->key(), reader_ticket->path());
            };
            auto& registry = Orchestrator::BuildJobRegistry::instance();
            const auto waiter = registry.register_gate_waiter(ctx.job_id);
            struct WaiterGuard
            {
                const std::string& job_id;
                const std::shared_ptr<Orchestrator::BuildJobRegistry::GateWaiter>& waiter;
                ~WaiterGuard() { Orchestrator::BuildJobRegistry::instance().unregister_gate_waiter(job_id, waiter); }
            } waiter_guard{ctx.job_id, waiter};

            auto row_still_queued = [&]() {
                if (job_entry && job_entry->cancel_requested.load())
                {
                    return false;
                }
                auto row = write_queue->submit([&](Storage::Database& db) { return Storage::get_build_job(db, ctx.job_id); }).get();
                return row.has_value() && row->has_value() && (*row)->status == expected_status;
            };

            const std::filesystem::path slot_dir = Orchestrator::gate_slot_dir(ctx.gate_lock_dir);
            const std::string owner = Orchestrator::format_daemon_gate_slot_owner(ctx.job_id, ctx.session_id, ctx.action);
            const int capacity = Orchestrator::resolve_test_concurrency_concurrent().value;
            std::optional<std::chrono::steady_clock::time_point> last_row_check;
            std::optional<std::chrono::steady_clock::time_point> last_reclaim_check;
            std::string last_detail;
            // The wait's age rides in phaseDetail (re-published at
            // least every 30 s) and the wait line also goes to server.log (on
            // every change of reason, else every 10 min) -- a stdio kaarne.exe's
            // stderr is captured nowhere, so a long wait was invisible.
            const auto wait_started = std::chrono::steady_clock::now();
            std::optional<std::chrono::steady_clock::time_point> last_published;
            std::optional<std::chrono::steady_clock::time_point> last_server_log;
            for (;;)
            {
                if (job_entry && job_entry->cancel_requested.load())
                {
                    return GateWaitOutcome::Abandoned; // cancelled after its web phase
                }
                const auto now = std::chrono::steady_clock::now();
                if (!last_row_check || now - *last_row_check >= registry.gate_lock_poll_interval())
                {
                    if (!row_still_queued())
                    {
                        return GateWaitOutcome::Abandoned;
                    }
                    last_row_check = now;
                }
                std::string blocked = reader_block_reason();
                // A MANUAL holder that died (a `gate
                // take` whose shell exited) is reclaimed here under the
                // unchanged dual rule (reclaim_stale_gate_lock: resolved pid
                // dead AND no test image; an unresolved pid needs 60 min; no
                // owner.txt / no pid = past 60 s). Before this only the exclusive
                // phase's wait_for_gate_lock applied it, which a phased job
                // only reaches AFTER this wait -- so a dead manual lock
                // blocked every phased job until a restart. A daemon owner
                // line is left to its own paths (exclusive-phase waiter,
                // startup reconcile, cancel's dead-job release): its pid=
                // is rewritten child -> host between children, so a live
                // job can briefly name a dead child. At most one process
                // snapshot per gate_lock_poll_interval(). After a reclaim,
                // go round again: block reason, slot, re-check -- never a
                // slot in the same pass as the reclaim.
                if (!blocked.empty() && (!last_reclaim_check || now - *last_reclaim_check >= registry.gate_lock_poll_interval()))
                {
                    std::error_code exists_ec;
                    if (std::filesystem::exists(ctx.gate_lock_dir, exists_ec) && !exists_ec)
                    {
                        last_reclaim_check = now;
                        // A dir with NO owner.txt is judged
                        // too (reclaimed past the unparseable-owner grace).
                        const auto lock_owner = Orchestrator::read_gate_lock_owner(ctx.gate_lock_dir);
                        // A daemon owner whose job thread stalled.
                        if (lock_owner && Orchestrator::is_daemon_gate_lock_owner(*lock_owner) &&
                            reclaim_stalled_job_gate_lock(write_queue, ctx.gate_lock_dir))
                        {
                            continue;
                        }
                        Orchestrator::GateLockReclaimInfo reclaim_info;
                        if ((!lock_owner || !Orchestrator::is_daemon_gate_lock_owner(*lock_owner)) &&
                            Orchestrator::reclaim_stale_gate_lock(ctx.gate_lock_dir, Orchestrator::gate_lock_test_image_name(), &reclaim_info) ==
                                Orchestrator::GateLockStaleCheck::Reclaimed)
                        {
                            std::cerr << "Kaarne: build job " << ctx.job_id << " (GATE-SLICES) reclaimed a stale manual gate lock "
                                      << kaarne::utf8_string(ctx.gate_lock_dir) << " held by: "
                                      << cap_log_line(lock_owner ? Orchestrator::gate_lock_owner_display(*lock_owner) : std::string("(no owner.txt)"), 512)
                                      << " (" << reclaim_info.message << ")" << std::endl;
                            continue;
                        }
                    }
                }
                if (blocked.empty())
                {
                    if (slot.try_acquire(slot_dir, capacity, owner))
                    {
                        // Reader order: slot first, THEN re-check -- a writer
                        // that took the lock in between is seen here, or sees
                        // this slot in its own drain (BuildJobRegistry.hpp).
                        blocked = reader_block_reason();
                        if (blocked.empty())
                        {
                            if (!registry.commit_gate_waiter(waiter) || !row_still_queued())
                            {
                                slot.release();
                                return GateWaitOutcome::Abandoned;
                            }
                            return GateWaitOutcome::Acquired;
                        }
                        slot.release();
                    }
                    else
                    {
                        const auto slots = Orchestrator::list_gate_slots(slot_dir, /*prune=*/false);
                        blocked = "all " + std::to_string(capacity) + " machine-wide concurrent-phase slot(s) are in use (" +
                            std::to_string(slots.size()) + " held" + (slots.empty() ? std::string() : "; first: " + cap_log_line(slots.front().owner, 256)) + ")";
                    }
                }
                const auto tick = std::chrono::steady_clock::now();
                const bool changed = blocked != last_detail;
                if (changed || !last_published || tick - *last_published >= std::chrono::seconds(30))
                {
                    last_detail = blocked;
                    last_published = tick;
                    const auto age_sec = std::chrono::duration_cast<std::chrono::seconds>(tick - wait_started).count();
                    publish_gate_phase(ctx.job_id, "concurrent-queued", blocked + " (waiting " + std::to_string(age_sec) + " s)", records);
                    const std::string line = "build job " + ctx.job_id + " (GATE-SLICES) waiting " + std::to_string(age_sec) +
                        " s to start its concurrent phase: " + cap_log_line(blocked, 768);
                    if (changed)
                    {
                        std::cerr << "Kaarne: " << line << std::endl;
                    }
                    if (changed || !last_server_log || tick - *last_server_log >= std::chrono::minutes(10))
                    {
                        last_server_log = tick;
                        kaarne::append_server_log_line(line);
                    }
                }
                if (!registry.wait_gate_tick(waiter, Orchestrator::gate_waiter_poll_interval()))
                {
                    return GateWaitOutcome::Abandoned;
                }
            }
        }

        // The wait for a machine-wide WEB-TEST
        // slot (`<gate dir>.web-slots/web-slot-<i>.slot`, i < resolve_web_test_
        // concurrency()), taken by every web run (the `webtest` action and the
        // `web` phase of test/all/scoped jobs) and held for the node run only.
        // Unlike the concurrent-phase slots it neither yields to nor blocks the
        // gate lock. The row stays 'queued' (`expected_status`) while it waits;
        // `queueReason` names the slot via the published "web-queued" phase.
        // Acquired / Abandoned (cancelled, shutdown, the row no longer queued).
        // An empty web_slot_gate_dir (no machine-wide dir resolved) never waits.
        [[nodiscard]] GateWaitOutcome wait_for_web_slot(Storage::WriteQueue* write_queue, const BuildJobSpawnContext& ctx,
            Orchestrator::GateSlotHold& slot, std::string_view expected_status = "queued",
            const std::shared_ptr<Orchestrator::BuildJobRegistry::Entry>& job_entry = nullptr)
        {
            if (ctx.web_slot_gate_dir.empty())
            {
                return GateWaitOutcome::Acquired;
            }
            auto& registry = Orchestrator::BuildJobRegistry::instance();
            const auto waiter = registry.register_gate_waiter(ctx.job_id);
            struct WaiterGuard
            {
                const std::string& job_id;
                const std::shared_ptr<Orchestrator::BuildJobRegistry::GateWaiter>& waiter;
                ~WaiterGuard() { Orchestrator::BuildJobRegistry::instance().unregister_gate_waiter(job_id, waiter); }
            } waiter_guard{ctx.job_id, waiter};

            const auto row_still_queued = [&]() {
                if (job_entry && job_entry->cancel_requested.load())
                {
                    return false;
                }
                auto row = write_queue->submit([&](Storage::Database& db) { return Storage::get_build_job(db, ctx.job_id); }).get();
                return row.has_value() && row->has_value() && (*row)->status == expected_status;
            };

            const std::filesystem::path slot_dir = Orchestrator::web_slot_dir(ctx.web_slot_gate_dir);
            const std::string owner = Orchestrator::format_daemon_gate_slot_owner(ctx.job_id, ctx.session_id, ctx.action, "web");
            const int capacity = Orchestrator::resolve_web_test_concurrency().value;
            std::optional<std::chrono::steady_clock::time_point> last_row_check;
            std::string last_detail;
            for (;;)
            {
                const auto now = std::chrono::steady_clock::now();
                if (!last_row_check || now - *last_row_check >= registry.gate_lock_poll_interval())
                {
                    if (!row_still_queued())
                    {
                        return GateWaitOutcome::Abandoned;
                    }
                    last_row_check = now;
                }
                if (slot.try_acquire(slot_dir, capacity, owner, Orchestrator::kWebSlotPrefix))
                {
                    if (!registry.commit_gate_waiter(waiter) || !row_still_queued())
                    {
                        slot.release();
                        return GateWaitOutcome::Abandoned;
                    }
                    return GateWaitOutcome::Acquired;
                }
                const auto slots = Orchestrator::list_gate_slots(slot_dir, /*prune=*/false);
                const std::string blocked = "all " + std::to_string(capacity) + " machine-wide web-test slot(s) (web-slot-N) are in use (" +
                    std::to_string(slots.size()) + " held" + (slots.empty() ? std::string() : "; first: " + cap_log_line(slots.front().owner, 256)) + ")";
                if (blocked != last_detail)
                {
                    last_detail = blocked;
                    publish_gate_phase(ctx.job_id, "web-queued", blocked, {});
                    std::cerr << "Kaarne: build job " << ctx.job_id << " waiting to start its web run: " << blocked << std::endl;
                }
                if (!registry.wait_gate_tick(waiter, Orchestrator::gate_waiter_poll_interval()))
                {
                    return GateWaitOutcome::Abandoned;
                }
            }
        }

        // After a phased job took the gate lock for its exclusive phase: no
        // concurrent phase (a live slot) and no foreign kaarne_tests.exe may
        // still be running. New readers cannot start meanwhile (the lock
        // exists). false = cancelled while draining. scope=cases and the
        // touched-exclusive step drain FIRST instead
        // (wait_for_gate_lock's GateDrainFirst); this is the full gate's.
        [[nodiscard]] bool drain_concurrent_phases(
            const BuildJobSpawnContext& ctx, const std::shared_ptr<Orchestrator::BuildJobRegistry::Entry>& entry, const std::vector<GatePhaseRecord>& records)
        {
            std::string last_detail;
            for (;;)
            {
                if (entry->cancel_requested.load())
                {
                    return false;
                }
                const std::string blocked = concurrent_drain_blocker(ctx);
                if (blocked.empty())
                {
                    return true;
                }
                if (blocked != last_detail)
                {
                    last_detail = blocked;
                    publish_gate_phase(ctx.job_id, "exclusive-draining", blocked, records);
                    std::cerr << "Kaarne: build job " << ctx.job_id << " (GATE-SLICES) holds the gate lock, draining before its exclusive phase: "
                              << blocked << std::endl;
                }
                std::this_thread::sleep_for(Orchestrator::gate_head_poll_interval());
            }
        }

        // The ingest row's `scope`:
        // quick|touched for a scoped test job, browser for a browser webtest.
        [[nodiscard]] std::string test_history_scope(const BuildJobSpawnContext& ctx)
        {
            if (ctx.action == "webtest")
            {
                return ctx.web_scope.browser ? "browser" : "";
            }
            return ctx.test_scope == TestScope::Kind::Full ? std::string() : std::string(TestScope::to_string(ctx.test_scope));
        }

        void finish_build_job_bookkeeping(Storage::WriteQueue* write_queue, const BuildJobSpawnContext& ctx, const std::string& status,
            int exit_code, const std::string& log_path, const std::string& verdict, const std::string& cancel_reason)
        {
            // Same tail as run_build_job_in_background's: finished line
            // (never for a session-lifecycle cancel), log pruning, the
            // origin-task note.
            // A scoped test job names its scope in both
            // lines -- "test scope=quick" is a self-check, never a gate.
            const std::string action_label =
                ctx.test_scope == TestScope::Kind::Full ? ctx.action : ctx.action + " scope=" + std::string(TestScope::to_string(ctx.test_scope));
            // Every caller has already written the
            // verdict/attestation and released the gate lock and the slot: the
            // per-case rows of this job's log (and its gate reruns') go in now,
            // before the "finished" line. noexcept; never changes the job.
            (void)kaarne::Build::ingest_build_job_test_cases(*write_queue, ctx.job_id, test_history_scope(ctx));
            if (cancel_reason.empty())
            {
                notify_build_job_owner(ctx.notify, ctx.job_id,
                    build_job_notification_prefix(ctx.job_id) + "finished exit=" + std::to_string(exit_code) + " log=" + log_path +
                        " | action=" + action_label + " status=" + status + " verdict=" + verdict);
            }
            prune_old_build_logs(build_job_log_dir(ctx.working_dir));
            if (ctx.origin_kind == "task" && !ctx.origin_id.empty())
            {
                const std::string note = "[build " + ctx.job_id + "] " + action_label + " · " + (status == "succeeded" ? "succeeded" : "failed") +
                    " (exit " + std::to_string(exit_code) + ") · verdict=" + verdict + " · " + log_path;
                auto noted = write_queue->submit([&](Storage::Database& db) { return Storage::update_task(db, ctx.origin_id, Storage::TaskUpdate{.note = note, .note_is_attestation = true}); })
                                 .get();
                if (!noted)
                {
                    std::cerr << "Kaarne: build job " << ctx.job_id
                              << " finished but its origin task note failed (task deleted/reassigned meanwhile?): " << noted.error().message << std::endl;
                }
            }
            // The throttled retention pass, last (after the owner was told).
            (void)kaarne::Build::maybe_purge_test_case_history(*write_queue);
        }

        void append_line_to_job_log(const std::string& log_path, const std::string& text)
        {
            if (log_path.empty())
            {
                return;
            }
            std::ofstream out(kaarne::path_from_utf8(log_path), std::ios::app | std::ios::binary);
            if (out.is_open())
            {
                out << text;
            }
        }

        // ==================================================================
        // GATE-WEB-PHASE -- when the resolved profile has a
        // `webTest` block, a top-level `test` or `all` job runs the web suite
        // FIRST, as phase `web` on the job's own row and log: the node probe,
        // command, parser and verdict. No gate lock, no ticket, no concurrent
        // slot, no scratch environment, no canary. A web phase that is not
        // green (red, no totals, timeout, crash, Node missing / too old)
        // makes the job red: the remaining phases are recorded
        // `skipped` with the reason, the gate lock is never taken and no
        // attestation is recorded. Its output never enters the text the
        // doctest summary parsing, the combined `[doctest] test cases:` line
        // or the attestation read. A profile without `webTest` never reaches
        // any of this (gate_runs_web_phase).
        // ==================================================================
        [[nodiscard]] bool gate_runs_web_phase(const BuildJobSpawnContext& ctx)
        {
            return ctx.attempt_of.empty() && (ctx.action == "test" || ctx.action == "all") && !ctx.direct_command.has_value() &&
                ctx.web_test.has_value() && !ctx.web_test->command.empty();
        }

        struct GateWebPhase
        {
            GatePhaseRecord record{.name = "web"};
            // The step's own result (status "" when Node failed the probe and
            // nothing was spawned).
            RunToCompletionResult run;
            bool green = false;
            bool cancelled = false;
            // summary.reason when not green: node-missing | node-too-old |
            // timeout | crashed | web-red | web-inconclusive | a cancel reason.
            std::string reason;
            // One line for the log / the skipped phases: why the suite did not run.
            std::string why;
            std::string log_path;
            // Merged into the job's summary: nodeVersion, webSummary,
            // webTotalsLines, webFailingTests, webFailureExcerpt.
            nlohmann::json summary_fields = nlohmann::json::object();
        };

        // Defined after the webtest helpers it reuses (probe, parser, verdict).
        [[nodiscard]] GateWebPhase run_gate_web_phase(Storage::WriteQueue* write_queue, const BuildJobSpawnContext& ctx,
            const std::shared_ptr<Orchestrator::BuildJobRegistry::Entry>& entry);

        // A gate job whose suite will not run after its web phase (web not
        // green, or cancelled / lock unavailable while waiting after it): the
        // skip line in the log, the row finished ONCE with `records` and the
        // web fields, the verdict (empty = none), the scheduler slot back, the
        // ordinary finished bookkeeping. A canceller in another process that
        // already closed the row keeps its terminal status.
        // `extra_summary` (default empty) is merged into
        // the summary last -- a scoped test job's scope/attestation/selection.
        void finish_gate_job_without_suite(Storage::WriteQueue* write_queue, const BuildJobSpawnContext& ctx, const GateWebPhase& web,
            const std::vector<GatePhaseRecord>& records, std::string status, const std::string& reason, const std::string& skip_line,
            const std::string& verdict, const std::string& cancel_reason, const nlohmann::json& extra_summary = nlohmann::json::object())
        {
            std::vector<std::string> tail = web.run.tail;
            if (!skip_line.empty())
            {
                append_line_to_job_log(web.log_path, skip_line + "\n");
                tail.push_back(skip_line);
            }
            while (tail.size() > kBuildLogTailLines)
            {
                tail.erase(tail.begin());
            }
            nlohmann::json summary{{"tail", tail}};
            if (!records.empty())
            {
                summary["phases"] = gate_phase_records_json(records);
            }
            add_memory_summary(summary, records);
            if (!reason.empty())
            {
                summary["reason"] = reason;
            }
            for (const auto& [key, value] : web.summary_fields.items())
            {
                summary[key] = value;
            }
            for (const auto& [key, value] : extra_summary.items())
            {
                summary[key] = value;
            }
            if (const auto* storage = storage_for_step(ctx); storage != nullptr && BuildStorage::records_provenance(*storage))
            {
                summary["storage"] = BuildStorage::summary_json(*storage, "", /*test_phase_ran=*/false); // No suite ran, so no banner
            }
            if (auto row = write_queue->submit([&](Storage::Database& db) { return Storage::get_build_job(db, ctx.job_id); }).get();
                row.has_value() && row->has_value() && (*row)->status != "running" && (*row)->status != "queued")
            {
                status = (*row)->status == "orphaned" ? std::string("orphaned") : std::string("cancelled");
            }
            const std::optional<int> exit_code = web.run.status.empty() ? std::nullopt : std::optional<int>(web.run.exit_code);
            (void)write_queue->submit([&](Storage::Database& db) { return Storage::finish_build_job(db, ctx.job_id, status, exit_code, row_summary_dump(summary)); })
                .get();
            if (!verdict.empty())
            {
                (void)write_queue->submit([&](Storage::Database& db) { return Storage::set_build_job_verdict(db, ctx.job_id, verdict); }).get();
            }
            release_job_slot(ctx.job_class, ctx.scheduler_key);
            finish_build_job_bookkeeping(write_queue, ctx, status, exit_code.value_or(-1), web.log_path, verdict.empty() ? std::string("pending") : verdict,
                cancel_reason);
        }

        // The suite's phases a stopped web phase leaves unrun, as records.
        [[nodiscard]] GatePhaseRecord skipped_gate_phase(const std::string& name, const std::string& why)
        {
            return GatePhaseRecord{.name = name, .status = "skipped", .reason = why};
        }

        // ==================================================================
        // The CONDITIONAL `desktop` phase. The
        // desktop shell's Rust tests (desktop/src-tauri) were guarded only by
        // a manual `cargo test`: no build job ever ran `kaarne-build --system
        // cargo test`. When the resolved profile has a `desktopTest` block and
        // a changed path lies under its `paths` ("desktop/"), a top-level
        // `test`/`all` job (full gate) and a scoped job (quick/touched) run
        // `<launcher> --system cargo test` as phase `desktop`, after the web
        // phase and before any doctest slot or the gate lock. No such path ->
        // nothing is spawned and the phase is recorded `skipped` (the C++
        // gate's time is unchanged for every non-desktop change). Own
        // CARGO_TARGET_DIR under the cache root (KAARNE_CARGO_TARGET_DIR,
        // honoured by the generated launcher). A red / timeout / crash /
        // cancel ends the job red / cancelled exactly like a red web phase
        // (finish_gate_job_without_suite), no attestation.
        // ==================================================================
        // Defined with the webtest helpers further down.
        [[nodiscard]] std::vector<std::string> web_test_env_removals();

        [[nodiscard]] bool gate_runs_desktop_phase(const BuildJobSpawnContext& ctx)
        {
            return ctx.attempt_of.empty() && (ctx.action == "test" || ctx.action == "all") && !ctx.direct_command.has_value() &&
                ctx.desktop_test.has_value() && !ctx.desktop_test->paths.empty() && !ctx.launcher_path.empty();
        }

        // <cache root>/cargo-target-desktop/<repo slug>: one warm target dir per
        // repo; concurrent cargo runs serialize on cargo's own build-dir lock.
        [[nodiscard]] std::filesystem::path desktop_cargo_target_dir(const std::filesystem::path& working_dir)
        {
            std::string repo_slug = sanitize_path_component(kaarne::utf8_string(working_dir.parent_path().filename()));
            if (repo_slug.empty())
            {
                repo_slug = "repo";
            }
            return Orchestrator::cache_root() / "cargo-target-desktop" / repo_slug;
        }

        struct DesktopDecision
        {
            bool run = false;
            std::string why; // one log line: the rule that decided
        };

        // The full gate's decision: the worktree's changed paths against
        // merge-base(HEAD, primary tip) (the diff the scoped tier uses). An
        // unreadable diff cannot prove "no desktop change", so it runs the
        // phase (fail safe) and says so.
        [[nodiscard]] DesktopDecision decide_desktop_phase_for_full_gate(const BuildJobSpawnContext& ctx)
        {
            const auto primary = kaarne::Mcp::merge_admission_primary_checkout();
            const TestScope::ChangedPaths changed = TestScope::collect_changed_paths(
                ctx.working_dir, primary ? std::optional<std::filesystem::path>(*primary) : std::nullopt, 15000, std::string_view{});
            const TestScope::Selection selection = TestScope::select(TestScope::Kind::Quick, changed.paths, {}, {}, ctx.desktop_test->paths);
            DesktopDecision out;
            if (selection.desktop_touched)
            {
                out.run = true;
                out.why = std::to_string(selection.desktop_files.size()) + " changed path(s) under desktopTest.paths, e.g. " + selection.desktop_files.front();
            }
            else if (!changed.error.empty())
            {
                out.run = true;
                out.why = "the changed paths could not be read (" + changed.error + ") -- running the phase (fail safe)";
            }
            else
            {
                out.why = "no changed path under desktopTest.paths (" + std::to_string(changed.paths.size()) + " changed path(s) vs " + changed.base_ref + ")";
            }
            return out;
        }

    } // namespace

    // The struct and its contract are declared in ToolsBuild.hpp (detail).
    namespace detail
    {
        [[nodiscard]] CargoTestParse parse_cargo_test_output(const std::string& text)
        {
            CargoTestParse out;
            std::istringstream in(text);
            std::string line;
            const auto count_before = [](const std::string& l, const std::string& word) {
                const auto at = l.find(" " + word);
                if (at == std::string::npos)
                {
                    return 0;
                }
                std::size_t begin = at;
                while (begin > 0 && std::isdigit(static_cast<unsigned char>(l[begin - 1])))
                {
                    --begin;
                }
                return begin == at ? 0 : std::stoi(l.substr(begin, at - begin));
            };
            const std::string failed_suffix = " ... FAILED";
            while (std::getline(in, line))
            {
                if (!line.empty() && line.back() == '\r')
                {
                    line.pop_back();
                }
                if (line.starts_with("test result:"))
                {
                    ++out.result_lines;
                    out.passed += count_before(line, "passed");
                    out.failed += count_before(line, "failed");
                    out.ignored += count_before(line, "ignored");
                }
                else if (line.starts_with("test ") && line.ends_with(failed_suffix))
                {
                    out.failing_tests.push_back(line.substr(5, line.size() - 5 - failed_suffix.size()));
                }
            }
            return out;
        }
    } // namespace detail

    namespace
    {
        // Runs the phase. `row_running`: an earlier step already turned the row
        // 'running' (append to its log); else this is the first step. Never
        // finishes the row. Reuses GateWebPhase as the result carrier
        // (finish_gate_job_without_suite takes one); record.name is "desktop".
        [[nodiscard]] GateWebPhase run_gate_desktop_phase(Storage::WriteQueue* write_queue, const BuildJobSpawnContext& ctx,
            const std::shared_ptr<Orchestrator::BuildJobRegistry::Entry>& entry, bool row_running, const std::string& why_selected)
        {
            GateWebPhase out;
            out.record.name = "desktop";
            out.record.started_at = Orchestrator::utc_now_iso_millis();
            const auto started = std::chrono::steady_clock::now();
            const std::filesystem::path target_dir = desktop_cargo_target_dir(ctx.working_dir);
            std::error_code dir_ec;
            std::filesystem::create_directories(target_dir, dir_ec);

            JobStepOptions options;
            options.job_entry = entry;
            options.first_step = !row_running;
            options.finish_row = false;
            options.append_log = row_running;
            options.bare_env = true;
            options.bare_env_removals = web_test_env_removals();
            options.timeout_sec = ctx.desktop_test->timeoutSec;
            options.extra_env = {{"KAARNE_CARGO_TARGET_DIR", kaarne::utf8_string(target_dir)}};
            options.storage = storage_for_step(ctx); // The log's first line when this phase opens it
            options.banner = "Kaarne: GATE-CARGO phase \"desktop\" (" + why_selected + "; no gate lock, no concurrent slot) -- `" +
                kaarne::utf8_string(ctx.launcher_path.filename()) + " --system cargo test` with CARGO_TARGET_DIR=" + kaarne::utf8_string(target_dir) +
                ", timeout " + std::to_string(ctx.desktop_test->timeoutSec) + " s";
            const auto on_started = [&ctx](const std::string& started_log_path) {
                notify_build_job_owner(ctx.notify, ctx.job_id,
                    build_job_notification_prefix(ctx.job_id) + "started exit=- log=" + started_log_path + " | action=" + ctx.action +
                        " phase=desktop (GATE-CARGO)");
            };
            out.run = run_job_to_completion(write_queue, ctx.job_id, ctx.working_dir,
                build_job_launcher_command(ctx.launcher_path, "--system", {"cargo", "test"}), "desktop",
                row_running ? std::function<void(const std::string&)>{} : std::function<void(const std::string&)>{on_started},
                /*gate_hold=*/nullptr, /*check_canary=*/false, &options);
            out.record.finished_at = Orchestrator::utc_now_iso_millis();
            out.record.duration_sec = std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
            out.record.exit_code = out.run.exit_code;
            record_step_memory(out.record, out.run);
            out.log_path = out.run.log_path;

            const detail::CargoTestParse parse = detail::parse_cargo_test_output(out.run.full_log_text);
            out.cancelled = out.run.status == "cancelled";
            out.green = out.run.reason.empty() && !out.cancelled && out.run.status == "succeeded" && out.run.exit_code == 0 && parse.failed == 0;
            out.summary_fields["desktopSummary"] = nlohmann::json{{"passed", parse.passed}, {"failed", parse.failed}, {"ignored", parse.ignored},
                {"resultLines", parse.result_lines}, {"cargoTargetDir", kaarne::utf8_string(target_dir)}};
            if (!out.green && !parse.failing_tests.empty())
            {
                out.summary_fields["desktopFailingTests"] = parse.failing_tests;
            }
            if (out.green)
            {
                out.record.status = "succeeded";
                return out;
            }
            out.record.status = out.cancelled ? "cancelled" : "failed";
            if (!out.run.reason.empty())
            {
                out.reason = out.run.reason;
                out.why = out.cancelled ? "cancelled" : "the desktop phase ended with reason=" + out.run.reason;
            }
            else if (out.cancelled)
            {
                out.reason = "cancelled";
                out.why = "cancelled";
            }
            else
            {
                out.reason = "desktop-red";
                out.why = "cargo test exited " + std::to_string(out.run.exit_code) + " (" + std::to_string(parse.failed) + " failed)";
            }
            out.record.reason = out.reason;
            return out;
        }

        void run_phased_test_job(Storage::WriteQueue* write_queue, BuildJobSpawnContext ctx)
        {
            auto& registry = Orchestrator::BuildJobRegistry::instance();
            const kaarne::Build::BuildProfileGate gate = *ctx.gate;
            std::vector<GatePhaseRecord> records;
            // The web phase first (no gate lock, no concurrent slot; it takes a machine-wide web-test slot).
            const bool web_first = gate_runs_web_phase(ctx);
            // The conditional desktop phase: decided from the changed paths (bounded git reads, nothing spawned).
            const bool desktop_configured = gate_runs_desktop_phase(ctx);
            const DesktopDecision desktop_decision = desktop_configured ? decide_desktop_phase_for_full_gate(ctx) : DesktopDecision{};
            const bool desktop_first = desktop_configured && desktop_decision.run;
            // Some phase before the doctest phases turns the row 'running' and opens the log.
            const bool pre_ran = web_first || desktop_first;
            publish_gate_phase(ctx.job_id, web_first ? "web" : (desktop_first ? "desktop" : "concurrent-queued"), "", records);
            struct PhaseStateGuard
            {
                const std::string& job_id;
                ~PhaseStateGuard() { Orchestrator::BuildJobRegistry::instance().clear_job_phase(job_id); }
            } phase_state_guard{ctx.job_id};

            // One registration for the whole job (every phase): taken before
            // the web phase when there is one, else after the slot.
            std::shared_ptr<Orchestrator::BuildJobRegistry::Entry> entry;
            struct EntryGuard
            {
                const std::string& job_id;
                const std::shared_ptr<Orchestrator::BuildJobRegistry::Entry>& entry;
                ~EntryGuard()
                {
                    if (entry)
                    {
                        Orchestrator::BuildJobRegistry::instance().unregister_job(job_id, entry);
                    }
                }
            } entry_guard{ctx.job_id, entry};

            std::optional<GateWebPhase> web;
            if (pre_ran)
            {
                entry = registry.register_multi_step_job(ctx.job_id);
            }
            if (web_first)
            {
                web = run_gate_web_phase(write_queue, ctx, entry);
                records.push_back(web->record);
                if (!web->green)
                {
                    const std::string why = web->cancelled ? std::string("cancelled") : "the web phase is not green (" + web->why + ")";
                    records.push_back(skipped_gate_phase("concurrent", why));
                    records.push_back(skipped_gate_phase("exclusive", why));
                    finish_gate_job_without_suite(write_queue, ctx, *web, records, web->cancelled ? "cancelled" : "failed", web->reason,
                        "Kaarne: GATE-WEB phases \"concurrent\" and \"exclusive\" SKIPPED -- " + why +
                            " (no concurrent slot taken, the gate lock never taken, no attestation)",
                        web->cancelled ? "inconclusive" : "red", web->run.cancel_reason);
                    return;
                }
                publish_gate_phase(ctx.job_id, "concurrent-queued", "", records);
            }

            // The desktop phase, only when desktop/** changed.
            if (desktop_configured && !desktop_first)
            {
                records.push_back(skipped_gate_phase("desktop", desktop_decision.why));
            }
            if (desktop_first)
            {
                publish_gate_phase(ctx.job_id, "desktop", "", records);
                GateWebPhase desktop = run_gate_desktop_phase(write_queue, ctx, entry, /*row_running=*/web.has_value(), desktop_decision.why);
                records.push_back(desktop.record);
                // The web phase's summary fields stay on the row; the desktop's ride beside them.
                if (web.has_value())
                {
                    for (const auto& [key, value] : web->summary_fields.items())
                    {
                        if (!desktop.summary_fields.contains(key))
                        {
                            desktop.summary_fields[key] = value;
                        }
                    }
                }
                web = std::move(desktop); // from here `web` is the last pre-suite phase (log path, summary fields)
                if (!web->green)
                {
                    const std::string why = web->cancelled ? std::string("cancelled") : "the desktop phase is not green (" + web->why + ")";
                    records.push_back(skipped_gate_phase("concurrent", why));
                    records.push_back(skipped_gate_phase("exclusive", why));
                    finish_gate_job_without_suite(write_queue, ctx, *web, records, web->cancelled ? "cancelled" : "failed", web->reason,
                        "Kaarne: GATE-CARGO phases \"concurrent\" and \"exclusive\" SKIPPED -- " + why +
                            " (no concurrent slot taken, the gate lock never taken, no attestation)",
                        web->cancelled ? "inconclusive" : "red", web->run.cancel_reason);
                    return;
                }
                publish_gate_phase(ctx.job_id, "concurrent-queued", "", records);
            }

            // (1) A concurrent-phase slot. Nothing has run: an abandoned wait
            // leaves the row exactly as the canceller/shutdown left it --
            // unless a web phase already ran (the row is ours to close).
            // A FIFO reader
            // exactly like the scoped quick step -- its own ticket
            // (key = the row's queued_at, phase=concurrent) makes it yield to
            // the held lock and to OLDER tickets only; without one it yielded
            // to EVERY live ticket and a queue that never emptied starved it
            // for hours. The ticket is block-scoped: gone (RAII, every exit)
            // before the phase spawns, so a writer's drain then sees the slot,
            // and long before this job's own exclusive ticket (same key) below.
            Orchestrator::GateSlotHold slot;
            GateWaitOutcome concurrent_wait = GateWaitOutcome::Abandoned;
            {
                std::string reader_queued_at;
                if (auto row = write_queue->submit([&](Storage::Database& db) { return Storage::get_build_job(db, ctx.job_id); }).get();
                    row.has_value() && row->has_value())
                {
                    reader_queued_at = (*row)->queued_at;
                }
                std::string reader_key = Orchestrator::gate_ticket_key_from_utc(reader_queued_at);
                if (reader_key.empty())
                {
                    reader_queued_at = Orchestrator::utc_now_iso_millis();
                    reader_key = Orchestrator::gate_ticket_key_from_utc(reader_queued_at);
                }
                Orchestrator::GateTicketHold reader_ticket(Orchestrator::gate_ticket_dir(ctx.gate_lock_dir), reader_key,
                    Orchestrator::format_daemon_gate_ticket_owner(ctx.job_id, ctx.session_id, ctx.action, reader_queued_at, "concurrent"));
                concurrent_wait = wait_for_concurrent_slot(write_queue, ctx, slot, records, pre_ran ? "running" : "queued", entry, &reader_ticket);
            }
            if (concurrent_wait != GateWaitOutcome::Acquired)
            {
                if (pre_ran)
                {
                    records.push_back(skipped_gate_phase("concurrent", "cancelled"));
                    records.push_back(skipped_gate_phase("exclusive", "cancelled"));
                    finish_gate_job_without_suite(write_queue, ctx, *web, records, "cancelled", entry->cancel_reason,
                        "Kaarne: GATE-WEB phases \"concurrent\" and \"exclusive\" SKIPPED -- cancelled while waiting for a concurrent-phase slot", "",
                        entry->cancel_reason);
                    return;
                }
                release_job_slot(ctx.job_class, ctx.scheduler_key);
                return;
            }

            if (!entry)
            {
                entry = registry.register_multi_step_job(ctx.job_id);
            }

            // The canary spans the whole job: baseline before phase 1,
            // compared after the last phase.
            JobStartCanary job_start = begin_job_canary(write_queue, ctx.job_id, ctx.working_dir);
            const auto& canary_baseline = job_start.baseline;

            const Platform::CommandSpec test_command = build_job_launcher_command(ctx.launcher_path, "test");
            // After a web phase the row is running and the log
            // exists (the doctest phases append to it); `full_text` -- what the
            // attestation parses -- never holds the web output.
            std::string log_path = web ? web->log_path : std::string();
            std::string full_text;
            std::vector<std::string> last_tail;
            bool row_running = web.has_value();
            auto on_started = [&ctx](const std::string& started_log_path) {
                notify_build_job_owner(ctx.notify, ctx.job_id,
                    build_job_notification_prefix(ctx.job_id) + "started exit=- log=" + started_log_path + " | action=" + ctx.action +
                        " phase=concurrent (GATE-SLICES)");
            };
            auto run_phase = [&](GatePhaseRecord& record, const std::string& args, const GateLockHold* hold, const std::string& banner) {
                JobStepOptions options;
                options.job_entry = entry;
                options.first_step = !row_running;
                options.finish_row = false;
                options.append_log = row_running;
                options.extra_env = {{"KAARNE_TEST_ARGS", args}};
                options.banner = job_start.take_banner_with_note(banner);
                options.storage = &ctx.storage; // env, first log line, banner check
                record.started_at = Orchestrator::utc_now_iso_millis();
                const auto started = std::chrono::steady_clock::now();
                RunToCompletionResult result = run_job_to_completion(write_queue, ctx.job_id, ctx.working_dir, test_command, ctx.action,
                    row_running ? std::function<void(const std::string&)>{} : std::function<void(const std::string&)>{on_started}, hold,
                    /*check_canary=*/false, &options);
                row_running = true;
                record.finished_at = Orchestrator::utc_now_iso_millis();
                record.duration_sec = std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
                record.exit_code = result.exit_code;
                record_step_memory(record, result);
                record.status = result.status;
                record.reason = result.reason;
                record.watchdog = gate_watchdog_line(result.full_log_text, gate.watchdogRegex).value_or(std::string());
                record.summary = parse_run_summary(result, gate.summaryRegex);
                if (!result.log_path.empty())
                {
                    log_path = result.log_path;
                }
                full_text += result.full_log_text;
                last_tail = result.tail;
                return result;
            };

            // (2) The concurrent phase.
            GatePhaseRecord concurrent{.name = "concurrent"};
            publish_gate_phase(ctx.job_id, "concurrent", "", records);
            const RunToCompletionResult r1 = run_phase(concurrent, gate.concurrentArgs, nullptr,
                "Kaarne: GATE-SLICES phase 1/2 \"concurrent\" (KAARNE_TEST_ARGS=" + gate.concurrentArgs +
                    ") -- no gate lock; holding concurrent-phase slot " + kaarne::utf8_string(slot.path().filename()));
            slot.release();
            records.push_back(concurrent);

            const int max_reds = std::max(1, gate.maxRedsBeforeStop);
            const bool exclusive_despite_red = BuildStorage::records_provenance(ctx.storage);
            std::string skip_reason;
            // A linger kill (reason crashed / test-child-gone) goes through the
            // same cancel_if_present tier and so also sets the entry's flag --
            // it is a crash, never an operator cancel: checked first.
            if (!r1.reason.empty() && r1.status != "cancelled")
            {
                skip_reason = "concurrent phase ended with reason=" + r1.reason;
            }
            else if (entry->cancel_requested.load() || r1.status == "cancelled")
            {
                skip_reason = "cancelled";
            }
            // Under a non-default storage override (a Postgres job) the
            // suite is red by construction; the red-based branches below must
            // not hide the exclusive phase (the pg driver/cluster cases). Cancel,
            // a crash reason and gate-lock-unavailable above/below still skip.
            else if (exclusive_despite_red)
            {
                // watchdog / no summary / reds: the exclusive phase still runs
            }
            else if (!concurrent.watchdog.empty())
            {
                skip_reason = "concurrent phase hit the watchdog (" + concurrent.watchdog + ")";
            }
            else if (!concurrent.summary.matched)
            {
                skip_reason = "concurrent phase printed no parseable summary";
            }
            else if (concurrent.summary.failed >= max_reds)
            {
                skip_reason = "concurrent phase already has " + std::to_string(concurrent.summary.failed) + " red(s) (maxRedsBeforeStop " +
                    std::to_string(max_reds) + ")";
            }

            // (3) + (4) The exclusive phase, under the lock.
            GatePhaseRecord exclusive{.name = "exclusive"};
            GateLockHold gate_hold;
            std::optional<RunToCompletionResult> r2;
            bool lock_unavailable = false;
            if (skip_reason.empty())
            {
                std::string queued_at;
                if (auto row = write_queue->submit([&](Storage::Database& db) { return Storage::get_build_job(db, ctx.job_id); }).get();
                    row.has_value() && row->has_value())
                {
                    queued_at = (*row)->queued_at;
                }
                std::string key = Orchestrator::gate_ticket_key_from_utc(queued_at);
                if (key.empty())
                {
                    queued_at = Orchestrator::utc_now_iso_millis();
                    key = Orchestrator::gate_ticket_key_from_utc(queued_at);
                }
                Orchestrator::GateTicketHold ticket(Orchestrator::gate_ticket_dir(ctx.gate_lock_dir), key,
                    Orchestrator::format_daemon_gate_ticket_owner(ctx.job_id, ctx.session_id, ctx.action, queued_at, "exclusive"));
                ctx.gate_ticket = &ticket;
                publish_gate_phase(ctx.job_id, "exclusive-queued", "waiting for the machine-wide gate lock to run its exclusive phase", records);
                const GateWaitOutcome outcome = wait_for_gate_lock(write_queue, ctx, gate_hold, "running", entry, "exclusive");
                ctx.gate_ticket = nullptr;
                ticket.release();
                if (outcome == GateWaitOutcome::Unavailable)
                {
                    lock_unavailable = true;
                    skip_reason = "gate lock dir \"" + kaarne::utf8_string(ctx.gate_lock_dir) + "\" could not be created";
                }
                else if (outcome != GateWaitOutcome::Acquired)
                {
                    skip_reason = "cancelled";
                }
                else if (!drain_concurrent_phases(ctx, entry, records))
                {
                    skip_reason = "cancelled";
                }
                else
                {
                    ctx.gate_hold = &gate_hold;
                    publish_gate_phase(ctx.job_id, "exclusive", "", records);
                    r2 = run_phase(exclusive, gate.exclusiveArgs, &gate_hold,
                        "Kaarne: GATE-SLICES phase 2/2 \"exclusive\" (KAARNE_TEST_ARGS=" + gate.exclusiveArgs +
                            ") -- under the machine-wide gate lock " + kaarne::utf8_string(ctx.gate_lock_dir));
                }
            }
            if (!r2)
            {
                exclusive.status = "skipped";
                exclusive.reason = skip_reason;
                const std::string line = "Kaarne: GATE-SLICES phase 2/2 \"exclusive\" SKIPPED -- " + skip_reason + " (the gate lock was " +
                    (gate_hold.held ? std::string("released") : std::string("never taken")) + ")\n";
                append_line_to_job_log(log_path, line);
                full_text += line;
                last_tail.push_back(line.substr(0, line.size() - 1));
            }
            records.push_back(exclusive);

            // Overall status + the canary over the whole job. The entry flag
            // alone means an operator cancel only when no step ended with a
            // linger reason (see the skip decision above).
            const bool linger_ended = (!r1.reason.empty() && r1.status != "cancelled") || (r2 && !r2->reason.empty() && r2->status != "cancelled");
            const bool cancelled =
                r1.status == "cancelled" || (r2 && r2->status == "cancelled") || (entry->cancel_requested.load() && !linger_ended);
            std::string status;
            std::string reason = !r1.reason.empty() ? r1.reason : (r2 ? r2->reason : std::string());
            if (cancelled)
            {
                status = "cancelled";
            }
            else if (r1.status == "succeeded" && r2 && r2->status == "succeeded")
            {
                status = "succeeded";
            }
            else
            {
                status = "failed";
            }
            const int exit_code = r2 ? r2->exit_code : r1.exit_code;
            {
                const auto canary_after = capture_canary_snapshot(ctx.working_dir);
                const auto mismatch = compare_canary_snapshots(canary_baseline, canary_after);
                const std::string result_json = mismatch ? nlohmann::json{{"status", "mismatch"}, {"file", *mismatch}}.dump()
                                                         : nlohmann::json{{"status", "identical"}}.dump();
                (void)write_queue->submit([&](Storage::Database& db) { return Storage::set_build_job_canary_result(db, ctx.job_id, result_json); })
                    .get();
                if (mismatch)
                {
                    const std::string line =
                        "Kaarne: CANARY MISMATCH: " + *mismatch + " changed during this job (mtime/sha256 differ from job start) -- failing the job (reason=canary)\n";
                    append_line_to_job_log(log_path, line);
                    full_text += line;
                    last_tail.push_back(line.substr(0, line.size() - 1));
                    status = "failed";
                    reason = "canary";
                }
            }

            // The combined summary -- only when BOTH phases printed one.
            std::optional<GateSummary> combined;
            std::string combined_doctest_line;
            if (r2 && concurrent.summary.matched && exclusive.summary.matched)
            {
                GateSummary sum;
                sum.matched = true;
                sum.total = concurrent.summary.total + exclusive.summary.total;
                sum.passed = concurrent.summary.passed + exclusive.summary.passed;
                sum.failed = concurrent.summary.failed + exclusive.summary.failed;
                // Every phase skips the other's cases: registered - run.
                sum.skipped = std::max(0, concurrent.summary.total + concurrent.summary.skipped - sum.total);
                combined = sum;
                const std::string lines = "Kaarne: GATE-SLICES combined summary of phase \"concurrent\" (" + std::to_string(concurrent.summary.total) +
                    " cases, " + std::to_string(static_cast<long long>(concurrent.duration_sec + 0.5)) + " s, no lock) + phase \"exclusive\" (" +
                    std::to_string(exclusive.summary.total) + " cases, " + std::to_string(static_cast<long long>(exclusive.duration_sec + 0.5)) +
                    " s, under the gate lock):\n[doctest] test cases: " + std::to_string(sum.total) + " | " + std::to_string(sum.passed) + " passed | " +
                    std::to_string(sum.failed) + " failed | " + std::to_string(sum.skipped) + " skipped\n";
                append_line_to_job_log(log_path, lines);
                full_text += lines;
                last_tail.push_back(lines.substr(0, lines.find('\n')));
                combined_doctest_line = "[doctest] test cases: " + std::to_string(sum.total) + " | " + std::to_string(sum.passed) + " passed | " +
                    std::to_string(sum.failed) + " failed | " + std::to_string(sum.skipped) + " skipped";
                last_tail.push_back(combined_doctest_line);
            }
            while (last_tail.size() > kBuildLogTailLines)
            {
                last_tail.erase(last_tail.begin());
            }

            // The row, once: terminal before any rerun child starts (the
            // same order the whole-suite path has).
            nlohmann::json summary_json{{"tail", last_tail}, {"phases", gate_phase_records_json(records)}};
            add_watchdog_summary(summary_json, records);
            add_memory_summary(summary_json, records);
            if (!reason.empty())
            {
                summary_json["reason"] = reason;
            }
            if (BuildStorage::records_provenance(ctx.storage))
            {
                summary_json["storage"] = BuildStorage::summary_json(ctx.storage, full_text, /*test_phase_ran=*/true); // GATE-SLICES doctest phases
                BuildStorage::add_pg_clusters_summary(summary_json, full_text);
            }
            if (web)
            {
                for (const auto& [key, value] : web->summary_fields.items())
                {
                    summary_json[key] = value;
                }
            }
            if (lock_unavailable)
            {
                summary_json["reason"] = "gate-lock-unavailable";
            }
            // doctestLines from each phase's TOP-LEVEL process
            // (never a nested child's lines a test logged) plus this job's own
            // combined line, recorded now; the compact response reads these
            // instead of re-scanning the log. All-legacy phases store nothing.
            if (r1.summary_structured || (r2 && r2->summary_structured))
            {
                std::vector<std::string> doctest_lines = r1.doctest_lines;
                if (r2)
                {
                    doctest_lines.insert(doctest_lines.end(), r2->doctest_lines.begin(), r2->doctest_lines.end());
                }
                if (!combined_doctest_line.empty())
                {
                    doctest_lines.push_back(combined_doctest_line);
                }
                summary_json["doctestLines"] = doctest_lines;
            }
            // A canceller in ANOTHER process (TIER 2: the dashboard, a session
            // stop) may already have closed the row -- between the phases, or
            // by killing the running phase's tree. Its verdict stands: keep
            // that terminal status, only add the phase records.
            if (auto row = write_queue->submit([&](Storage::Database& db) { return Storage::get_build_job(db, ctx.job_id); }).get();
                row.has_value() && row->has_value() && (*row)->status != "running")
            {
                status = (*row)->status == "orphaned" ? std::string("orphaned") : std::string("cancelled");
            }
            (void)write_queue
                ->submit([&](Storage::Database& db) { return Storage::finish_build_job(db, ctx.job_id, status, exit_code, row_summary_dump(summary_json)); })
                .get();

            // The verdict over both phases.
            std::string verdict;
            if (gate_watchdog_hit(r1.full_log_text, gate.watchdogRegex) || (r2 && gate_watchdog_hit(r2->full_log_text, gate.watchdogRegex)))
            {
                verdict = "red";
            }
            else if (run_reason_is_crash(r1.reason) || (r2 && run_reason_is_crash(r2->reason)))
            {
                // A phase killed as crashed/hung is red, never
                // green from summaries that happen to say 0 failed
                // and never a one-red rerun.
                verdict = "red";
            }
            else if (!concurrent.summary.matched)
            {
                verdict = "inconclusive";
            }
            else if (concurrent.summary.failed >= max_reds)
            {
                verdict = "red";
            }
            else if (!combined)
            {
                verdict = "inconclusive";
            }
            else if (combined->failed == 0)
            {
                verdict = "green";
            }
            else if (combined->failed >= max_reds)
            {
                verdict = "red";
            }
            else
            {
                // Exactly one red: name it from the phase that has it, then
                // the ordinary rerun chain -- still under the gate lock.
                const std::string& red_text = concurrent.summary.failed == 1 ? r1.full_log_text : r2->full_log_text;
                const auto failed_names = extract_failed_case_names(red_text);
                if (failed_names.size() == 1)
                {
                    publish_gate_phase(ctx.job_id, "rerun", failed_names.front(), records);
                    verdict = run_single_red_rerun_chain(write_queue, ctx, gate, failed_names.front());
                }
                else
                {
                    verdict = "inconclusive";
                }
            }
            // Every doctest phase must prove the backend the job
            // config chose (BuildStorage::check_banner): a mismatch, or a
            // postgres phase that printed no banner, is never a green.
            const std::array<const RunToCompletionResult*, 2> phase_runs{&r1, r2 ? &*r2 : nullptr};
            for (const RunToCompletionResult* phase_run : phase_runs)
            {
                if (phase_run == nullptr)
                {
                    continue;
                }
                if (const auto check = BuildStorage::check_banner(ctx.storage, phase_run->full_log_text); !check.ok)
                {
                    const std::string before = verdict;
                    verdict = BuildStorage::gate_verdict_with_banner(verdict, check);
                    if (verdict != before)
                    {
                        const std::string line = "Kaarne: STORAGE PROVENANCE: " + check.reason + " -- verdict " + before + " -> " + verdict + "\n";
                        append_line_to_job_log(log_path, line);
                    }
                }
            }
            // "green" means every phase actually succeeded: a
            // 0-failed sum on a job that failed/was cancelled anyway (canary
            // mismatch, a cancel, a non-zero exit) proves nothing.
            if (verdict == "green" && status != "succeeded")
            {
                verdict = "inconclusive";
            }
            (void)write_queue->submit([&](Storage::Database& db) { return Storage::set_build_job_verdict(db, ctx.job_id, verdict); }).get();

            // Attestation: every phase green, nothing else.
            if (verdict == "green" && status == "succeeded" && combined && combined->failed == 0)
            {
                RunToCompletionResult primary;
                primary.job_id = ctx.job_id;
                primary.status = status;
                primary.exit_code = exit_code;
                primary.full_log_text = full_text;
                primary.log_path = log_path;
                (void)record_build_job_attestation(write_queue, ctx, primary);
            }

            ctx.gate_hold = nullptr;
            gate_hold.release();
            release_job_slot(ctx.job_class, ctx.scheduler_key);
            finish_build_job_bookkeeping(write_queue, ctx, status, exit_code, log_path, verdict, cancelled ? entry->cancel_reason : std::string());
        }

        // Area scope: the area list is read by TestScope::read_area_list (ToolsBuildAreas.hpp), at submit (refusals are
        // invalid params, no row) and again at run time (a restart survivor, or a working tree edited in between).

        // ==================================================================
        // The Implementer tier (docs/build-test-scopes.md) --
        // `build action=test scope="quick"|"touched"`, the Implementer's light
        // self-check. ONE build_job row and ONE log, like the phased gate, but
        // NOT the gate:
        //
        //   0. SELECTION (no lock, nothing spawned but bounded git reads): the
        //      worktree's changed paths against merge-base(HEAD, primary tip)
        //      (TestScope::collect_changed_paths), the include-impact map of
        //      the worktree's own tests/*.cpp, TestScope::select.
        //   1. `web` -- the gate's own web phase (run_gate_web_phase), only
        //      when a webTest path changed; skipped otherwise.
        //   2. `quick` -- the reviewed quick set Q (KAARNE_QUICK) plus, for
        //      scope=touched, the CONCURRENT cases of the impacted test files
        //      (`--kaarne-quick --kaarne-files=...`), under a machine-wide
        //      concurrent-phase SLOT (a reader: it yields to the gate lock),
        //      never the gate lock. Never an exclusive case: tests/main.cpp
        //      drops every exclusive case from the quick selection.
        //   3. `touched-exclusive` -- scope=touched only, only when a test file
        //      the change touched DIRECTLY carries exclusive cases: one
        //      `--kaarne-phase=exclusive -sf=<those files>` run ALONE, under the
        //      gate lock (GATE-FIFO ticket -> lock -> drain), skipped when the
        //      quick step is not green. Exclusive cases thus only ever run
        //      alone under the lock, never as part of the quick set.
        //
        // NEVER scope='full': a GREEN job with
        // an explicit `base` (ctx.lane_base) records ONE scope='lane' row via
        // record_build_job_attestation (light evidence: the steps' summed
        // count + this job's own selection flags, which the filter detector
        // then ignores); without a base it records nothing (`attestation:
        // skipped: no base`). Every doctest step's args still carry
        // TestScope::kFilteredRunMarker, so `build action=attest` on this log
        // is refused as a filtered run by the unchanged attest path (a manual
        // lane row does not exist). No single-red rerun
        // chain either: the verdict is the steps' own (green / red /
        // inconclusive). NEVER touches dispatch_mutex_ or
        // AgentSessionRegistry; every DB access is write_queue->submit(...).
        // get() from this job thread.
        // ==================================================================
        void run_scoped_test_job(Storage::WriteQueue* write_queue, BuildJobSpawnContext ctx)
        {
            auto& registry = Orchestrator::BuildJobRegistry::instance();
            const std::string scope_name(TestScope::to_string(ctx.test_scope));
            const std::string attestation_note = ctx.lane_base.empty()
                ? "not applicable: scope=" + scope_name +
                    " is the Implementer self-check tier and no `base` was given -- no lane row (pass base=<lane tip> to record one); "
                    "only a full `build action=test` job records scope=full (docs/build-test-scopes.md)"
                : "scope=" + scope_name + " with base " + ctx.lane_base +
                    ": a green job records ONE scope=lane attestation (never scope=full); only a full `build action=test` job records "
                    "scope=full (docs/build-test-scopes.md)";

            // A restart survivor whose profile lost its phased gate (the
            // submit path refuses that up front): fail it, nothing ran.
            if (!ctx.gate.has_value() || !ctx.gate->phased() || ctx.gate_lock_dir.empty())
            {
                const std::string why = "build action=test scope=" + scope_name +
                    ": the build profile has no phased gate (gate.phases) or no gate lock dir -- the job never ran";
                std::cerr << "Kaarne: build job " << ctx.job_id << " failed: " << why << std::endl;
                const nlohmann::json summary{{"tail", nlohmann::json::array({why})}, {"scope", scope_name}, {"attestation", attestation_note},
                    {"reason", "no-phased-gate"}};
                (void)write_queue->submit([&](Storage::Database& db) { return Storage::finish_build_job(db, ctx.job_id, "failed", std::nullopt, row_summary_dump(summary)); })
                    .get();
                release_job_slot(ctx.job_class, ctx.scheduler_key);
                notify_build_job_owner(ctx.notify, ctx.job_id,
                    build_job_notification_prefix(ctx.job_id) + "finished exit=- log= | action=test scope=" + scope_name + " status=failed verdict=pending (" + why +
                        ")");
                return;
            }
            const kaarne::Build::BuildProfileGate gate = *ctx.gate;

            std::vector<GatePhaseRecord> records;
            publish_gate_phase(ctx.job_id, "concurrent-queued", "selecting the " + scope_name + " test set", records);
            struct PhaseStateGuard
            {
                const std::string& job_id;
                ~PhaseStateGuard() { Orchestrator::BuildJobRegistry::instance().clear_job_phase(job_id); }
            } phase_state_guard{ctx.job_id};
            const std::shared_ptr<Orchestrator::BuildJobRegistry::Entry> entry = registry.register_multi_step_job(ctx.job_id);
            struct EntryGuard
            {
                const std::string& job_id;
                const std::shared_ptr<Orchestrator::BuildJobRegistry::Entry>& entry;
                ~EntryGuard() { Orchestrator::BuildJobRegistry::instance().unregister_job(job_id, entry); }
            } entry_guard{ctx.job_id, entry};

            // (0) The selection.
            const auto primary = kaarne::Mcp::merge_admission_primary_checkout();
            const TestScope::ChangedPaths changed = TestScope::collect_changed_paths(
                ctx.working_dir, primary ? std::optional<std::filesystem::path>(*primary) : std::nullopt, 15000, ctx.lane_base);
            TestScope::WebPaths web_paths;
            if (ctx.web_test.has_value())
            {
                web_paths.paths = ctx.web_test->paths;
                web_paths.exclude = ctx.web_test->exclude;
            }
            const bool area_scope = ctx.test_scope == TestScope::Kind::Area;
            const TestScope::ImpactMap impact_map = ctx.test_scope == TestScope::Kind::Touched || area_scope
                ? TestScope::build_impact_map_from_tree(ctx.working_dir)
                : TestScope::ImpactMap{};
            const bool desktop_configured = ctx.desktop_test.has_value() && !ctx.desktop_test->paths.empty();
            // Area scope: the list (at the base, else the
            // working tree's), then select_area. A refusal -- no list, a list
            // the reader refuses, an unknown id, an empty diff, a changed file
            // outside the area -- ends the job HERE: before the web phase, any
            // concurrent-phase slot, ticket or gate lock; the row fails with
            // the reason, no verdict, no attestation (the no-phased-gate shape).
            std::optional<TestScope::AreaSelection> area;
            std::string area_list_source;
            if (area_scope)
            {
                const TestScope::AreaListRead list = TestScope::read_area_list(ctx.working_dir, ctx.lane_base);
                area_list_source = list.source;
                std::string refusal_reason = list.reason;
                std::string refusal_text = list.reason.empty() ? std::string()
                                                               : "area run area=" + ctx.area_id + ": refused (" + list.reason + ") -- " + list.message;
                nlohmann::json refusal_selection{{"scope", scope_name}, {"area", ctx.area_id}, {"depth", std::string(TestScope::to_string(ctx.area_depth))},
                    {"list", list.source}, {"diff", TestScope::changed_paths_json(changed)}};
                if (list.areas.has_value())
                {
                    area = TestScope::select_area(*list.areas, ctx.area_id, ctx.area_depth, changed.paths, impact_map, web_paths,
                        desktop_configured ? ctx.desktop_test->paths : std::vector<std::string>{});
                    refusal_reason = area->refusal;
                    refusal_text = TestScope::area_refusal_text(*area);
                    if (area->refusal == TestScope::kAreaUnknownReason)
                    {
                        refusal_text += " (" + TestScope::unknown_area_text(*list.areas, ctx.area_id) + ")";
                    }
                    nlohmann::json chosen = TestScope::area_selection_json(*area);
                    for (const auto& [key, value] : refusal_selection.items())
                    {
                        chosen[key] = value;
                    }
                    refusal_selection = std::move(chosen);
                }
                if (!refusal_reason.empty())
                {
                    std::cerr << "Kaarne: build job " << ctx.job_id << " refused: " << refusal_text << std::endl;
                    nlohmann::json tail = nlohmann::json::array();
                    std::istringstream lines(refusal_text);
                    for (std::string line; std::getline(lines, line);)
                    {
                        tail.push_back("Kaarne: SCOPE " + line);
                    }
                    const nlohmann::json summary{{"tail", tail}, {"scope", scope_name}, {"reason", refusal_reason}, {"selection", refusal_selection},
                        {"phases", nlohmann::json::array()}, {"gateLockTaken", false},
                        {"attestation", "skipped: refused (" + refusal_reason + ") before any step ran -- nothing recorded, no lane row"}};
                    (void)write_queue
                        ->submit([&](Storage::Database& db) { return Storage::finish_build_job(db, ctx.job_id, "failed", std::nullopt, row_summary_dump(summary)); })
                        .get();
                    release_job_slot(ctx.job_class, ctx.scheduler_key);
                    notify_build_job_owner(ctx.notify, ctx.job_id,
                        build_job_notification_prefix(ctx.job_id) + "finished exit=- log= | action=test scope=" + scope_name + " area=" + ctx.area_id +
                            " status=failed verdict=pending (refused: " + refusal_reason + ")");
                    return;
                }
            }
            const TestScope::Selection selection = area ? area->touched
                                                        : TestScope::select(ctx.test_scope, changed.paths, impact_map, web_paths,
                                                              desktop_configured ? ctx.desktop_test->paths : std::vector<std::string>{});
            nlohmann::json selection_json = area ? TestScope::area_selection_json(*area) : TestScope::selection_json(selection);
            selection_json["diff"] = TestScope::changed_paths_json(changed);
            if (area)
            {
                selection_json["list"] = area_list_source;
            }
            if (ctx.test_scope == TestScope::Kind::Touched || area)
            {
                selection_json["impactMapTestFiles"] = impact_map.test_files.size();
            }
            const bool wants_exclusive =
                (ctx.test_scope == TestScope::Kind::Touched || area.has_value()) && !selection.exclusive_test_files.empty();
            // The doctest step's phase RECORD name: "area" for the area scope, "quick" for quick/touched. Its gate
            // TICKET keeps phase=quick for every scope: is_reader_gate_ticket is read by every kaarne.exe on the machine,
            // including builds older than this code, and a ticket named otherwise would be read there as a writer.
            const std::string step_name = area ? std::string("area") : std::string("quick");
            const nlohmann::json scope_summary{{"scope", scope_name}, {"attestation", attestation_note}, {"selection", selection_json}};
            std::string selection_lines = "Kaarne: SCOPE " + scope_name + " diff base " + (changed.base_ref.empty() ? std::string("(none)") : changed.base_ref) +
                (changed.error.empty() ? std::string() : " [" + changed.error + "]") + ", " + std::to_string(changed.paths.size()) + " changed path(s)";
            for (const auto& stray : changed.ignored_stray)
            {
                selection_lines += "\nKaarne: SCOPE   ignored stray conninfo-named untracked file (not a change): " + stray;
            }
            for (const auto& change : selection.changes)
            {
                std::string tests;
                for (const auto& file : change.tests)
                {
                    tests += (tests.empty() ? "" : ",") + file;
                }
                selection_lines += "\nKaarne: SCOPE   " + change.path + " [" + change.kind + "] " + change.rule + (tests.empty() ? std::string() : " -> " + tests);
            }
            if (area)
            {
                selection_lines += "\nKaarne: SCOPE area " + area->area_id + " (list: " + area_list_source + ", depth " +
                    std::string(TestScope::to_string(area->depth)) + "): " + std::to_string(area->concurrent_files.size()) +
                    " test file(s) = the area's tests + always.files + " + std::to_string(area->changed_test_files.size()) +
                    " changed test file(s) + the include map's reach; " + std::to_string(area->guards.size()) + " guard pattern(s) (always.cases)";
                if (!area->list_incomplete.empty())
                {
                    std::string files;
                    for (const auto& file : area->list_incomplete)
                    {
                        files += (files.empty() ? "" : ", ") + file;
                    }
                    selection_lines += "\nKaarne: SCOPE list is incomplete: the include map reaches " + files + ", which areas." + area->area_id +
                        ".tests and always.files do not name (it runs)";
                }
            }
            selection_lines += "\nKaarne: SCOPE " +
                (area ? std::string("step area = the files above") : std::string("quick set = KAARNE_QUICK")) +
                (area || selection.impacted_test_files.empty() ? std::string()
                                                               : " + concurrent cases of " + std::to_string(selection.impacted_test_files.size()) + " impacted test file(s)") +
                "; exclusive step: " + (wants_exclusive ? std::to_string(selection.exclusive_test_files.size()) + " touched test file(s), alone under the gate lock" : std::string("none")) +
                "; web phase: " + (selection.web_touched ? "yes" : "no (no web file changed)") +
                (desktop_configured ? "; desktop phase: " + std::string(selection.desktop_touched ? "yes" : "no (no desktop file changed)") : std::string()) +
                "; " + attestation_note;

            // (1) The web phase, only when a web file changed.
            std::optional<GateWebPhase> web;
            if (selection.web_touched && gate_runs_web_phase(ctx))
            {
                publish_gate_phase(ctx.job_id, "web", "", records);
                web = run_gate_web_phase(write_queue, ctx, entry);
                records.push_back(web->record);
                append_line_to_job_log(web->log_path, selection_lines + "\n");
                if (!web->green)
                {
                    const std::string why = web->cancelled ? std::string("cancelled") : "the web phase is not green (" + web->why + ")";
                    records.push_back(skipped_gate_phase(step_name, why));
                    if (wants_exclusive)
                    {
                        records.push_back(skipped_gate_phase("touched-exclusive", why));
                    }
                    finish_gate_job_without_suite(write_queue, ctx, *web, records, web->cancelled ? "cancelled" : "failed", web->reason,
                        "Kaarne: SCOPE " + scope_name + " step \"" + step_name + "\" SKIPPED -- " + why + " (no slot taken, the gate lock never taken, no attestation)",
                        web->cancelled ? "inconclusive" : "red", web->run.cancel_reason, scope_summary);
                    return;
                }
            }
            else
            {
                records.push_back(skipped_gate_phase("web", selection.web_touched ? "the profile has no webTest block" : "no web file changed"));
            }

            // (1b) GATE-CARGO -- the desktop phase, only when a desktop file changed
            // (full web fields stay on the row; the desktop's ride beside them).
            if (desktop_configured && selection.desktop_touched && gate_runs_desktop_phase(ctx))
            {
                publish_gate_phase(ctx.job_id, "desktop", "", records);
                GateWebPhase desktop = run_gate_desktop_phase(write_queue, ctx, entry, /*row_running=*/web.has_value(),
                    std::to_string(selection.desktop_files.size()) + " changed path(s) under desktopTest.paths, e.g. " + selection.desktop_files.front());
                records.push_back(desktop.record);
                if (web.has_value())
                {
                    for (const auto& [key, value] : web->summary_fields.items())
                    {
                        if (!desktop.summary_fields.contains(key))
                        {
                            desktop.summary_fields[key] = value;
                        }
                    }
                }
                else
                {
                    append_line_to_job_log(desktop.log_path, selection_lines + "\n");
                }
                web = std::move(desktop); // from here `web` is the last pre-suite phase (log path, summary fields)
                if (!web->green)
                {
                    const std::string why = web->cancelled ? std::string("cancelled") : "the desktop phase is not green (" + web->why + ")";
                    records.push_back(skipped_gate_phase(step_name, why));
                    if (wants_exclusive)
                    {
                        records.push_back(skipped_gate_phase("touched-exclusive", why));
                    }
                    finish_gate_job_without_suite(write_queue, ctx, *web, records, web->cancelled ? "cancelled" : "failed", web->reason,
                        "Kaarne: SCOPE " + scope_name + " step \"" + step_name + "\" SKIPPED -- " + why + " (no slot taken, the gate lock never taken, no attestation)",
                        web->cancelled ? "inconclusive" : "red", web->run.cancel_reason, scope_summary);
                    return;
                }
            }
            else if (desktop_configured)
            {
                records.push_back(skipped_gate_phase("desktop", selection.desktop_touched ? "the desktop phase is not enabled for this job" : "no desktop file changed"));
            }

            // The row's own
            // queued_at keys BOTH of this job's gate tickets -- the quick
            // step's FIFO reader ticket and (as a priority key) the touched-
            // exclusive step's writer ticket.
            std::string row_queued_at;
            if (auto row = write_queue->submit([&](Storage::Database& db) { return Storage::get_build_job(db, ctx.job_id); }).get();
                row.has_value() && row->has_value())
            {
                row_queued_at = (*row)->queued_at;
            }
            std::string row_key = Orchestrator::gate_ticket_key_from_utc(row_queued_at);
            if (row_key.empty())
            {
                row_queued_at = Orchestrator::utc_now_iso_millis();
                row_key = Orchestrator::gate_ticket_key_from_utc(row_queued_at);
            }

            // (2) The quick step: a concurrent-phase slot, never the gate lock.
            // A FIFO reader -- it yields to the lock and to OLDER
            // tickets only, and its own ticket (held until the slot is) keeps
            // a full gate queued AFTER this job from taking the lock first.
            publish_gate_phase(ctx.job_id, "concurrent-queued", "", records);
            Orchestrator::GateSlotHold slot;
            const auto quick_wait_started = std::chrono::steady_clock::now();
            GateWaitOutcome quick_wait = GateWaitOutcome::Abandoned;
            {
                Orchestrator::GateTicketHold reader_ticket(Orchestrator::gate_ticket_dir(ctx.gate_lock_dir), row_key,
                    Orchestrator::format_daemon_gate_ticket_owner(ctx.job_id, ctx.session_id, ctx.action, row_queued_at, "quick"));
                quick_wait = wait_for_concurrent_slot(write_queue, ctx, slot, records, web ? "running" : "queued", entry, &reader_ticket);
            } // the reader ticket goes once the slot is held: a writer's drain now sees the slot
            const double quick_queue_wait_sec = std::chrono::duration<double>(std::chrono::steady_clock::now() - quick_wait_started).count();
            if (quick_wait != GateWaitOutcome::Acquired)
            {
                if (web)
                {
                    records.push_back(skipped_gate_phase(step_name, "cancelled"));
                    finish_gate_job_without_suite(write_queue, ctx, *web, records, "cancelled", entry->cancel_reason,
                        "Kaarne: SCOPE " + scope_name + " step \"" + step_name + "\" SKIPPED -- cancelled while waiting for a concurrent-phase slot", "", entry->cancel_reason,
                        scope_summary);
                    return;
                }
                release_job_slot(ctx.job_class, ctx.scheduler_key);
                return;
            }

            JobStartCanary job_start = begin_job_canary(write_queue, ctx.job_id, ctx.working_dir);
            const auto& canary_baseline = job_start.baseline;

            const Platform::CommandSpec test_command = build_job_launcher_command(ctx.launcher_path, "test");
            std::string log_path = web ? web->log_path : std::string();
            std::vector<std::string> last_tail;
            bool row_running = web.has_value();
            auto on_started = [&ctx, &scope_name, &step_name](const std::string& started_log_path) {
                notify_build_job_owner(ctx.notify, ctx.job_id,
                    build_job_notification_prefix(ctx.job_id) + "started exit=- log=" + started_log_path + " | action=test scope=" + scope_name +
                        " phase=" + step_name + " (no gate lock)");
            };
            auto run_step = [&](GatePhaseRecord& record, const std::string& args, const GateLockHold* hold, const std::string& banner) {
                JobStepOptions options;
                options.job_entry = entry;
                options.first_step = !row_running;
                options.finish_row = false;
                options.append_log = row_running;
                options.extra_env = {{"KAARNE_TEST_ARGS", args}};
                options.banner = job_start.take_banner_with_note(banner);
                options.storage = &ctx.storage; // env, first log line (when this step opens it)
                record.started_at = Orchestrator::utc_now_iso_millis();
                const auto started = std::chrono::steady_clock::now();
                RunToCompletionResult result = run_job_to_completion(write_queue, ctx.job_id, ctx.working_dir, test_command, ctx.action,
                    row_running ? std::function<void(const std::string&)>{} : std::function<void(const std::string&)>{on_started}, hold,
                    /*check_canary=*/false, &options);
                row_running = true;
                record.finished_at = Orchestrator::utc_now_iso_millis();
                record.duration_sec = std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
                record.exit_code = result.exit_code;
                record_step_memory(record, result);
                record.status = result.status;
                record.reason = result.reason;
                record.watchdog = gate_watchdog_line(result.full_log_text, gate.watchdogRegex).value_or(std::string());
                record.summary = parse_run_summary(result, gate.summaryRegex);
                if (!result.log_path.empty())
                {
                    log_path = result.log_path;
                }
                last_tail = result.tail;
                return result;
            };

            const bool exclusive_despite_red = BuildStorage::records_provenance(ctx.storage);
            const int step_count = wants_exclusive ? 2 : 1;
            // Area scope: the area's files at its depth + the guards, the marker last (TestScope::area_step_args).
            const std::string quick_args = area ? TestScope::area_step_args(gate.concurrentArgs, area->depth, area->concurrent_files, area->guards)
                                                : TestScope::quick_step_args(gate.concurrentArgs, selection.impacted_test_files);
            GatePhaseRecord quick{.name = step_name};
            publish_gate_phase(ctx.job_id, "concurrent", "scope=" + scope_name, records);
            // The first line is a phase banner on purpose: it is
            // the command echo find_gate_filter_option reads (the marker).
            const RunToCompletionResult r1 = run_step(quick, quick_args, nullptr,
                "Kaarne: GATE-SLICES phase 1/" + std::to_string(step_count) + " \"" + step_name + "\" (KAARNE_TEST_ARGS=" + quick_args + ") -- scope=" + scope_name +
                    ": no gate lock, no exclusive phase, no attestation; holding concurrent-phase slot " + kaarne::utf8_string(slot.path().filename()) +
                    (web ? std::string() : "\n" + selection_lines));
            slot.release();
            quick.queue_wait_sec = quick_queue_wait_sec;
            records.push_back(quick);

            // (3) A directly touched exclusive test file: alone, under the lock.
            GatePhaseRecord exclusive{.name = "touched-exclusive"};
            GateLockHold gate_hold;
            std::optional<RunToCompletionResult> r2;
            bool lock_unavailable = false;
            if (wants_exclusive)
            {
                std::string skip_reason;
                if (!r1.reason.empty() && r1.status != "cancelled")
                {
                    skip_reason = "the " + step_name + " step ended with reason=" + r1.reason;
                }
                else if (entry->cancel_requested.load() || r1.status == "cancelled")
                {
                    skip_reason = "cancelled";
                }
                else if (exclusive_despite_red)
                {
                    // A non-default storage job (Postgres) is red by
                    // construction -- the touched exclusive file still runs.
                }
                else if (!quick.watchdog.empty())
                {
                    skip_reason = "the " + step_name + " step hit the watchdog (" + quick.watchdog + ")";
                }
                else if (!quick.summary.matched)
                {
                    skip_reason = "the " + step_name + " step printed no parseable summary";
                }
                else if (quick.summary.failed > 0)
                {
                    skip_reason = "the " + step_name + " step is red (" + std::to_string(quick.summary.failed) + " failed) -- fix it first; the exclusive step would only spend lock time";
                }
                if (skip_reason.empty())
                {
                    // A PRIORITY ticket ("0" + the row's key) -- this
                    // short step queues ahead of every waiting full gate; it
                    // still waits for the current holder and still drains.
                    const auto exclusive_wait_started = std::chrono::steady_clock::now();
                    Orchestrator::GateTicketHold ticket(Orchestrator::gate_ticket_dir(ctx.gate_lock_dir), Orchestrator::gate_priority_ticket_key(row_key),
                        Orchestrator::format_daemon_gate_ticket_owner(ctx.job_id, ctx.session_id, ctx.action, row_queued_at, "exclusive"));
                    ctx.gate_ticket = &ticket;
                    publish_gate_phase(ctx.job_id, "exclusive-queued",
                        "waiting for the machine-wide gate lock to run the touched exclusive test file(s) alone (priority ticket: ahead of every "
                        "waiting full gate, behind the current holder)",
                        records);
                    // drain first, then lock (owns no lock while it cannot start).
                    const GateDrainFirst drain_first{.blocker = [&ctx]() { return concurrent_drain_blocker(ctx); },
                        .on_wait = [&](const std::string& detail) { publish_gate_phase(ctx.job_id, "exclusive-draining", detail, records); }};
                    const GateWaitOutcome outcome = wait_for_gate_lock(write_queue, ctx, gate_hold, "running", entry, "exclusive", &drain_first);
                    ctx.gate_ticket = nullptr;
                    ticket.release();
                    const bool drained = outcome == GateWaitOutcome::Acquired;
                    exclusive.queue_wait_sec = std::chrono::duration<double>(std::chrono::steady_clock::now() - exclusive_wait_started).count();
                    if (outcome == GateWaitOutcome::Unavailable)
                    {
                        lock_unavailable = true;
                        skip_reason = "gate lock dir \"" + kaarne::utf8_string(ctx.gate_lock_dir) + "\" could not be created";
                    }
                    else if (!drained)
                    {
                        skip_reason = "cancelled";
                    }
                    else
                    {
                        ctx.gate_hold = &gate_hold;
                        publish_gate_phase(ctx.job_id, "exclusive", "scope=" + scope_name + ": the touched exclusive test file(s), alone", records);
                        const std::string exclusive_args = TestScope::exclusive_step_args(gate.exclusiveArgs, selection.exclusive_test_files);
                        r2 = run_step(exclusive, exclusive_args, &gate_hold,
                            "Kaarne: GATE-SLICES phase 2/2 \"touched-exclusive\" (KAARNE_TEST_ARGS=" + exclusive_args +
                                ") -- scope=" + scope_name + ": the exclusive cases of the directly touched test file(s), alone, under the machine-wide gate lock " +
                                kaarne::utf8_string(ctx.gate_lock_dir) + "; no attestation");
                    }
                }
                if (!r2)
                {
                    exclusive.status = "skipped";
                    exclusive.reason = skip_reason;
                    const std::string line = "Kaarne: SCOPE step \"touched-exclusive\" SKIPPED -- " + skip_reason + " (the gate lock was " +
                        (gate_hold.held ? std::string("released") : std::string("never taken")) + ")";
                    append_line_to_job_log(log_path, line + "\n");
                    last_tail.push_back(line);
                }
                records.push_back(exclusive);
            }

            // Status, canary, verdict -- the steps' own; no rerun chain.
            const bool linger_ended = (!r1.reason.empty() && r1.status != "cancelled") || (r2 && !r2->reason.empty() && r2->status != "cancelled");
            const bool cancelled =
                r1.status == "cancelled" || (r2 && r2->status == "cancelled") || (entry->cancel_requested.load() && !linger_ended);
            std::string status;
            std::string reason = !r1.reason.empty() ? r1.reason : (r2 ? r2->reason : std::string());
            if (cancelled)
            {
                status = "cancelled";
            }
            else if (r1.status == "succeeded" && (!wants_exclusive || (r2 && r2->status == "succeeded")))
            {
                status = "succeeded";
            }
            else
            {
                status = "failed";
            }
            const int exit_code = r2 ? r2->exit_code : r1.exit_code;
            {
                const auto canary_after = capture_canary_snapshot(ctx.working_dir);
                const auto mismatch = compare_canary_snapshots(canary_baseline, canary_after);
                const std::string result_json = mismatch ? nlohmann::json{{"status", "mismatch"}, {"file", *mismatch}}.dump()
                                                         : nlohmann::json{{"status", "identical"}}.dump();
                (void)write_queue->submit([&](Storage::Database& db) { return Storage::set_build_job_canary_result(db, ctx.job_id, result_json); })
                    .get();
                if (mismatch)
                {
                    const std::string line =
                        "Kaarne: CANARY MISMATCH: " + *mismatch + " changed during this job (mtime/sha256 differ from job start) -- failing the job (reason=canary)";
                    append_line_to_job_log(log_path, line + "\n");
                    last_tail.push_back(line);
                    status = "failed";
                    reason = "canary";
                }
            }
            // queue wait vs run, per step and in total -- waiting is
            // visible, never folded into a step's run time.
            double queue_wait_total_sec = 0.0;
            double run_total_sec = 0.0;
            {
                std::string line = "Kaarne: SCOPE timing (queue wait vs run):";
                for (const auto& record : records)
                {
                    if (record.status == "skipped")
                    {
                        continue;
                    }
                    run_total_sec += record.duration_sec;
                    queue_wait_total_sec += record.queue_wait_sec.value_or(0.0);
                    char part[160] = {};
                    std::snprintf(part, sizeof(part), " %s queued %.1f s, ran %.1f s;", record.name.c_str(), record.queue_wait_sec.value_or(0.0),
                        record.duration_sec);
                    line += part;
                }
                char total[96] = {};
                std::snprintf(total, sizeof(total), " total queued %.1f s, ran %.1f s", queue_wait_total_sec, run_total_sec);
                line += total;
                append_line_to_job_log(log_path, line + "\n");
                last_tail.push_back(line);
            }
            while (last_tail.size() > kBuildLogTailLines)
            {
                last_tail.erase(last_tail.begin());
            }

            std::string verdict;
            if (gate_watchdog_hit(r1.full_log_text, gate.watchdogRegex) || (r2 && gate_watchdog_hit(r2->full_log_text, gate.watchdogRegex)))
            {
                verdict = "red";
            }
            else if (run_reason_is_crash(r1.reason) || (r2 && run_reason_is_crash(r2->reason)))
            {
                verdict = "red";
            }
            else if (!quick.summary.matched)
            {
                verdict = "inconclusive";
            }
            else if (quick.summary.failed > 0 || (r2 && exclusive.summary.matched && exclusive.summary.failed > 0))
            {
                verdict = "red";
            }
            else if (wants_exclusive && (!r2 || !exclusive.summary.matched))
            {
                verdict = "inconclusive";
            }
            else
            {
                verdict = "green";
            }
            if (verdict == "green" && status != "succeeded")
            {
                verdict = "inconclusive";
            }
            // Under an override, each doctest
            // step (quick, touched-exclusive) must prove the job's backend, as
            // in a full job: a scoped test never silently runs another backend.
            // The web/desktop pre-phases are not test phases and are never
            // banner-checked.
            for (const RunToCompletionResult* step_run : std::array<const RunToCompletionResult*, 2>{&r1, r2 ? &*r2 : nullptr})
            {
                if (step_run == nullptr)
                {
                    continue;
                }
                if (const auto check = BuildStorage::check_banner(ctx.storage, step_run->full_log_text); !check.ok)
                {
                    const std::string before = verdict;
                    verdict = BuildStorage::gate_verdict_with_banner(verdict, check);
                    if (verdict != before)
                    {
                        append_line_to_job_log(log_path, "Kaarne: STORAGE PROVENANCE: " + check.reason + " -- verdict " + before + " -> " + verdict + "\n");
                    }
                }
            }

            // A GREEN light job with an explicit base records ONE
            // scope='lane' attestation (never scope='full'); without a base, or
            // on any non-green outcome, nothing. Recorded BEFORE the row is
            // finished and the verdict set, so a reader that sees the verdict
            // sees the attestation too. The summary is the SUM of the steps
            // (quick + the touched-exclusive step), the filter detector ignores
            // exactly this job's own selection flags.
            std::string lane_attestation_note;
            if (verdict == "green" && status == "succeeded" && quick.summary.matched)
            {
                LightJobEvidence light;
                DoctestGateSummary sum;
                sum.total = quick.summary.total;
                sum.passed = quick.summary.passed;
                sum.failed = quick.summary.failed;
                sum.skipped = quick.summary.skipped;
                if (r2 && exclusive.summary.matched)
                {
                    sum.total += exclusive.summary.total;
                    sum.passed += exclusive.summary.passed;
                    sum.failed += exclusive.summary.failed;
                    sum.skipped = std::max<long long>(0, static_cast<long long>(quick.summary.total) + quick.summary.skipped - sum.total);
                }
                sum.line = "[doctest] test cases: " + std::to_string(sum.total) + " | " + std::to_string(sum.passed) + " passed | " +
                    std::to_string(sum.failed) + " failed | " + std::to_string(sum.skipped) + " skipped";
                light.summary = sum;
                light.selection_flags = TestScope::selection_flag_tokens(selection.exclusive_test_files);
                RunToCompletionResult attest_input;
                attest_input.job_id = ctx.job_id;
                attest_input.status = status;
                attest_input.exit_code = exit_code;
                attest_input.log_path = log_path;
                attest_input.full_log_text = r1.full_log_text + (r2 ? "\n" + r2->full_log_text : std::string());
                lane_attestation_note = record_build_job_attestation(write_queue, ctx, attest_input, &light);
            }
            else if (!ctx.lane_base.empty())
            {
                lane_attestation_note = "skipped: the light job is not green (verdict " + (verdict.empty() ? std::string("none") : verdict) + ")";
            }

            run_post_attestation_hook(ctx.job_id); // test seam (no-op unless a test installs one)
            nlohmann::json summary_json{{"tail", last_tail}, {"phases", gate_phase_records_json(records)}, {"gateLockTaken", gate_hold.held || r2.has_value()},
                {"queueWaitSec", std::round(queue_wait_total_sec * 10.0) / 10.0}, {"runSec", std::round(run_total_sec * 10.0) / 10.0}};
            for (const auto& [key, value] : scope_summary.items())
            {
                summary_json[key] = value;
            }
            add_watchdog_summary(summary_json, records);
            add_memory_summary(summary_json, records);
            if (!lane_attestation_note.empty())
            {
                summary_json["attestation"] = lane_attestation_note;
            }
            if (!reason.empty())
            {
                summary_json["reason"] = reason;
            }
            if (lock_unavailable)
            {
                summary_json["reason"] = "gate-lock-unavailable";
            }
            if (BuildStorage::records_provenance(ctx.storage))
            {
                // The scoped job's doctest steps.
                summary_json["storage"] = BuildStorage::summary_json(
                    ctx.storage, r1.full_log_text + (r2 ? "\n" + r2->full_log_text : std::string()), /*test_phase_ran=*/true);
                BuildStorage::add_pg_clusters_summary(summary_json, r1.full_log_text + (r2 ? "\n" + r2->full_log_text : std::string()));
            }
            if (web)
            {
                for (const auto& [key, value] : web->summary_fields.items())
                {
                    summary_json[key] = value;
                }
            }
            if (r1.summary_structured || (r2 && r2->summary_structured))
            {
                std::vector<std::string> doctest_lines = r1.doctest_lines;
                if (r2)
                {
                    doctest_lines.insert(doctest_lines.end(), r2->doctest_lines.begin(), r2->doctest_lines.end());
                }
                summary_json["doctestLines"] = doctest_lines;
            }
            // A canceller in another process may already have closed the row.
            if (auto row = write_queue->submit([&](Storage::Database& db) { return Storage::get_build_job(db, ctx.job_id); }).get();
                row.has_value() && row->has_value() && (*row)->status != "running")
            {
                status = (*row)->status == "orphaned" ? std::string("orphaned") : std::string("cancelled");
            }
            (void)write_queue
                ->submit([&](Storage::Database& db) { return Storage::finish_build_job(db, ctx.job_id, status, exit_code, row_summary_dump(summary_json)); })
                .get();
            (void)write_queue->submit([&](Storage::Database& db) { return Storage::set_build_job_verdict(db, ctx.job_id, verdict); }).get();

            ctx.gate_hold = nullptr;
            gate_hold.release();
            release_job_slot(ctx.job_class, ctx.scheduler_key);
            finish_build_job_bookkeeping(write_queue, ctx, status, exit_code, log_path, verdict, cancelled ? entry->cancel_reason : std::string());
        }

        // ==================================================================
        // `build action=test
        // scope=cases cases=<doctest -tc pattern list> [repeat=1..3]`: exactly
        // the named cases, quick AND exclusive ones, `repeat` rounds, under the
        // machine-wide gate lock. A job of its own (docs/build-test-scopes.md
        // section 1c), deliberately NOT a branch of run_scoped_test_job: it
        // selects nothing from the diff, has no web/desktop phase and no
        // concurrent-phase slot.
        //
        //   * ONE row / ONE log. The job takes a gate ticket (the priority key of
        //     a touched-exclusive step) and the gate lock exactly like that step:
        //     a matching case may be exclusive, so the lock is held, the
        //     concurrent phases are drained, and every round runs under it.
        //   * Each round is one run_step with KAARNE_TEST_ARGS
        //     "-tc=<pattern> -tse=known_flaky" (TestScope::cases_step_args) and NO
        //     --kaarne-phase. The first red (or any non-green round) stops the job.
        //   * Verdict: green only when EVERY round printed a summary, failed == 0
        //     and total > 0 -- a pattern that matches no case is inconclusive,
        //     never green. A watchdog line or a crash is red.
        //   * NEVER attests: scope != full and no base, so no gate_attestation row
        //     is written (the marker also keeps the log a "filtered run" for
        //     `build action=attest`).
        //   * Under a storage override (a Postgres job) each round must print the
        //     backend banner (BuildStorage::check_banner), exactly as the scoped job.
        // NEVER touches dispatch_mutex_ or AgentSessionRegistry; every DB access is
        // write_queue->submit(...).get() from this job thread.
        // ==================================================================
        void run_cases_test_job(Storage::WriteQueue* write_queue, BuildJobSpawnContext ctx)
        {
            auto& registry = Orchestrator::BuildJobRegistry::instance();
            const std::string scope_name(TestScope::to_string(ctx.test_scope));
            const int rounds = std::clamp(ctx.cases_repeat, 1, TestScope::kMaxCasesRepeat);
            const std::string attestation_note =
                "not applicable: scope=cases is the Implementer's case-selection tier (never scope=full, no lane row); only a full `build action=test` "
                "job records scope=full (docs/build-test-scopes.md section 1c)";
            const nlohmann::json scope_summary{
                {"scope", scope_name}, {"attestation", attestation_note}, {"cases", ctx.cases}, {"repeat", rounds}};

            // A job that cannot run at all (a restart survivor whose profile lost
            // its phased gate or whose row lost its pattern; the submit path
            // refuses both up front): fail it, nothing ran.
            auto fail_unrun = [&](const std::string& why, const std::string& reason) {
                std::cerr << "Kaarne: build job " << ctx.job_id << " failed: " << why << std::endl;
                nlohmann::json summary{{"tail", nlohmann::json::array({why})}, {"reason", reason}};
                for (const auto& [key, value] : scope_summary.items())
                {
                    summary[key] = value;
                }
                (void)write_queue->submit([&](Storage::Database& db) { return Storage::finish_build_job(db, ctx.job_id, "failed", std::nullopt, row_summary_dump(summary)); })
                    .get();
                release_job_slot(ctx.job_class, ctx.scheduler_key);
                notify_build_job_owner(ctx.notify, ctx.job_id,
                    build_job_notification_prefix(ctx.job_id) + "finished exit=- log= | action=test scope=cases status=failed verdict=pending (" + why + ")");
            };
            if (!ctx.gate.has_value() || !ctx.gate->phased() || ctx.gate_lock_dir.empty())
            {
                fail_unrun("build action=test scope=cases: the build profile has no phased gate (gate.phases) or no gate lock dir -- the job never ran",
                    "no-phased-gate");
                return;
            }
            if (const std::string bad = TestScope::validate_cases_pattern(ctx.cases); !bad.empty())
            {
                fail_unrun("build action=test scope=cases: the row carries no usable `cases` pattern (" + bad + ") -- the job never ran", "no-cases");
                return;
            }
            const kaarne::Build::BuildProfileGate gate = *ctx.gate;

            std::vector<GatePhaseRecord> records;
            publish_gate_phase(ctx.job_id, "exclusive-queued", "scope=cases: " + ctx.cases, records);
            struct PhaseStateGuard
            {
                const std::string& job_id;
                ~PhaseStateGuard() { Orchestrator::BuildJobRegistry::instance().clear_job_phase(job_id); }
            } phase_state_guard{ctx.job_id};
            const std::shared_ptr<Orchestrator::BuildJobRegistry::Entry> entry = registry.register_multi_step_job(ctx.job_id);
            struct EntryGuard
            {
                const std::string& job_id;
                const std::shared_ptr<Orchestrator::BuildJobRegistry::Entry>& entry;
                ~EntryGuard() { Orchestrator::BuildJobRegistry::instance().unregister_job(job_id, entry); }
            } entry_guard{ctx.job_id, entry};

            // The row's own queued_at keys the gate ticket (as for a scoped job).
            std::string row_queued_at;
            if (auto row = write_queue->submit([&](Storage::Database& db) { return Storage::get_build_job(db, ctx.job_id); }).get();
                row.has_value() && row->has_value())
            {
                row_queued_at = (*row)->queued_at;
            }
            std::string row_key = Orchestrator::gate_ticket_key_from_utc(row_queued_at);
            if (row_key.empty())
            {
                row_queued_at = Orchestrator::utc_now_iso_millis();
                row_key = Orchestrator::gate_ticket_key_from_utc(row_queued_at);
            }

            // (1) Ticket -> drain -> gate lock (drain FIRST, so a job
            // that cannot start owns no lock), exactly like touched-exclusive.
            GateLockHold gate_hold;
            const auto wait_started = std::chrono::steady_clock::now();
            GateWaitOutcome outcome = GateWaitOutcome::Abandoned;
            bool drained = false;
            {
                Orchestrator::GateTicketHold ticket(Orchestrator::gate_ticket_dir(ctx.gate_lock_dir), Orchestrator::gate_priority_ticket_key(row_key),
                    Orchestrator::format_daemon_gate_ticket_owner(ctx.job_id, ctx.session_id, ctx.action, row_queued_at, "exclusive"));
                ctx.gate_ticket = &ticket;
                publish_gate_phase(ctx.job_id, "exclusive-queued",
                    "scope=cases: waiting for the machine-wide gate lock (the selected cases may be exclusive); priority ticket: ahead of every "
                    "waiting full gate, behind the current holder",
                    records);
                const GateDrainFirst drain_first{.blocker = [&ctx]() { return concurrent_drain_blocker(ctx); },
                    .on_wait = [&](const std::string& detail) { publish_gate_phase(ctx.job_id, "exclusive-draining", detail, records); }};
                outcome = wait_for_gate_lock(write_queue, ctx, gate_hold, "queued", entry, "exclusive", &drain_first);
                ctx.gate_ticket = nullptr;
                ticket.release();
            }
            drained = outcome == GateWaitOutcome::Acquired;
            const double lock_wait_sec = std::chrono::duration<double>(std::chrono::steady_clock::now() - wait_started).count();
            if (outcome == GateWaitOutcome::Unavailable)
            {
                gate_hold.release();
                fail_unrun("gate lock dir \"" + kaarne::utf8_string(ctx.gate_lock_dir) + "\" could not be created -- the job never ran",
                    "gate-lock-unavailable");
                return;
            }
            if (!drained)
            {
                // Cancelled or shutting down (the row stays queued for the next
                // start's reconcile). An in-process cancel stops at
                // TIER 1 (this job's registry entry) and closes no row -- the
                // still-'queued' row is ours to close; a cross-process cancel
                // already closed it (the row re-read ended the wait).
                gate_hold.release();
                if (entry->cancel_requested.load())
                {
                    nlohmann::json summary{{"reason", entry->cancel_reason.empty() ? std::string("cancelled") : entry->cancel_reason},
                        {"tail", nlohmann::json::array({"cancelled while waiting for the machine-wide gate lock -- the job never ran"})}};
                    for (const auto& [key, value] : scope_summary.items())
                    {
                        summary[key] = value;
                    }
                    (void)write_queue
                        ->submit([&](Storage::Database& db) -> std::expected<void, Error> {
                            auto current = Storage::get_build_job(db, ctx.job_id);
                            if (!current || !current->has_value() || (*current)->status != "queued")
                            {
                                return {};
                            }
                            return Storage::finish_build_job(db, ctx.job_id, "cancelled", std::nullopt, row_summary_dump(summary));
                        })
                        .get();
                }
                release_job_slot(ctx.job_class, ctx.scheduler_key);
                return;
            }

            JobStartCanary job_start = begin_job_canary(write_queue, ctx.job_id, ctx.working_dir);
            const auto& canary_baseline = job_start.baseline;

            const Platform::CommandSpec test_command = build_job_launcher_command(ctx.launcher_path, "test");
            std::string log_path;
            std::vector<std::string> last_tail;
            bool row_running = false;
            auto on_started = [&ctx](const std::string& started_log_path) {
                notify_build_job_owner(ctx.notify, ctx.job_id,
                    build_job_notification_prefix(ctx.job_id) + "started exit=- log=" + started_log_path +
                        " | action=test scope=cases phase=cases (gate lock held)");
            };
            ctx.gate_hold = &gate_hold;
            const std::string step_args = TestScope::cases_step_args(ctx.cases);

            // (2) The rounds: the first non-green one stops the job.
            std::vector<RunToCompletionResult> runs;
            std::vector<GatePhaseRecord> round_records;
            std::string stop_note;
            for (int round = 1; round <= rounds; ++round)
            {
                GatePhaseRecord record{.name = rounds == 1 ? std::string("cases") : "cases-" + std::to_string(round)};
                publish_gate_phase(ctx.job_id, "exclusive", "scope=cases round " + std::to_string(round) + "/" + std::to_string(rounds), records);
                JobStepOptions options;
                options.job_entry = entry;
                options.first_step = !row_running;
                options.finish_row = false;
                options.append_log = row_running;
                options.extra_env = {{"KAARNE_TEST_ARGS", step_args}};
                options.banner = job_start.take_banner_with_note(
                    "Kaarne: CASES round " + std::to_string(round) + "/" + std::to_string(rounds) + " (KAARNE_TEST_ARGS=" + step_args +
                    ") -- scope=cases: exactly the cases the pattern names, quick and exclusive, under the machine-wide gate lock " +
                    kaarne::utf8_string(ctx.gate_lock_dir) + "; no attestation");
                options.storage = &ctx.storage; // env, first log line (when this step opens it)
                record.started_at = Orchestrator::utc_now_iso_millis();
                const auto started = std::chrono::steady_clock::now();
                RunToCompletionResult result = run_job_to_completion(write_queue, ctx.job_id, ctx.working_dir, test_command, ctx.action,
                    row_running ? std::function<void(const std::string&)>{} : std::function<void(const std::string&)>{on_started}, &gate_hold,
                    /*check_canary=*/false, &options);
                row_running = true;
                record.finished_at = Orchestrator::utc_now_iso_millis();
                record.duration_sec = std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
                record.exit_code = result.exit_code;
                record_step_memory(record, result);
                record.status = result.status;
                record.reason = result.reason;
                record.watchdog = gate_watchdog_line(result.full_log_text, gate.watchdogRegex).value_or(std::string());
                record.summary = parse_run_summary(result, gate.summaryRegex);
                if (round == 1)
                {
                    record.queue_wait_sec = lock_wait_sec; // the one wait for the ticket + lock + drain
                }
                if (!result.log_path.empty())
                {
                    log_path = result.log_path;
                }
                last_tail = result.tail;
                const bool round_green = result.status == "succeeded" && result.reason.empty() && record.watchdog.empty() && record.summary.matched &&
                    record.summary.failed == 0 && record.summary.total > 0;
                runs.push_back(std::move(result));
                round_records.push_back(record);
                if (!round_green)
                {
                    if (round < rounds)
                    {
                        stop_note = "Kaarne: CASES round " + std::to_string(round) + "/" + std::to_string(rounds) + " is not green -- the remaining " +
                            std::to_string(rounds - round) + " round(s) are not run (the first red stops)";
                        append_line_to_job_log(log_path, stop_note + "\n");
                        last_tail.push_back(stop_note);
                    }
                    break;
                }
            }
            for (const auto& record : round_records)
            {
                records.push_back(record);
            }
            const RunToCompletionResult& last_run = runs.back();

            // (3) Status, canary, verdict.
            const bool any_linger = std::any_of(runs.begin(), runs.end(), [](const RunToCompletionResult& r) { return !r.reason.empty() && r.status != "cancelled"; });
            const bool any_cancelled = std::any_of(runs.begin(), runs.end(), [](const RunToCompletionResult& r) { return r.status == "cancelled"; });
            const bool cancelled = any_cancelled || (entry->cancel_requested.load() && !any_linger);
            std::string reason;
            for (const auto& run : runs)
            {
                if (!run.reason.empty())
                {
                    reason = run.reason;
                    break;
                }
            }
            const bool all_rounds_ran = static_cast<int>(round_records.size()) == rounds;
            const bool all_succeeded = std::all_of(runs.begin(), runs.end(), [](const RunToCompletionResult& r) { return r.status == "succeeded"; });
            std::string status = cancelled ? "cancelled" : ((all_rounds_ran && all_succeeded) ? "succeeded" : "failed");
            const int exit_code = last_run.exit_code;
            {
                const auto canary_after = capture_canary_snapshot(ctx.working_dir);
                const auto mismatch = compare_canary_snapshots(canary_baseline, canary_after);
                const std::string result_json = mismatch ? nlohmann::json{{"status", "mismatch"}, {"file", *mismatch}}.dump()
                                                         : nlohmann::json{{"status", "identical"}}.dump();
                (void)write_queue->submit([&](Storage::Database& db) { return Storage::set_build_job_canary_result(db, ctx.job_id, result_json); })
                    .get();
                if (mismatch)
                {
                    const std::string line =
                        "Kaarne: CANARY MISMATCH: " + *mismatch + " changed during this job (mtime/sha256 differ from job start) -- failing the job (reason=canary)";
                    append_line_to_job_log(log_path, line + "\n");
                    last_tail.push_back(line);
                    status = "failed";
                    reason = "canary";
                }
            }
            double run_total_sec = 0.0;
            {
                std::string line = "Kaarne: CASES timing (queue wait vs run):";
                for (const auto& record : records)
                {
                    if (record.status == "skipped")
                    {
                        continue;
                    }
                    run_total_sec += record.duration_sec;
                    char part[160] = {};
                    std::snprintf(part, sizeof(part), " %s queued %.1f s, ran %.1f s;", record.name.c_str(), record.queue_wait_sec.value_or(0.0),
                        record.duration_sec);
                    line += part;
                }
                char total[96] = {};
                std::snprintf(total, sizeof(total), " total queued %.1f s, ran %.1f s", lock_wait_sec, run_total_sec);
                line += total;
                append_line_to_job_log(log_path, line + "\n");
                last_tail.push_back(line);
            }
            while (last_tail.size() > kBuildLogTailLines)
            {
                last_tail.erase(last_tail.begin());
            }

            std::string verdict = "green";
            for (std::size_t i = 0; i < round_records.size() && verdict != "red"; ++i)
            {
                const GatePhaseRecord& record = round_records[i];
                const RunToCompletionResult& run = runs[i];
                if (!record.watchdog.empty() || gate_watchdog_hit(run.full_log_text, gate.watchdogRegex) || run_reason_is_crash(run.reason))
                {
                    verdict = "red";
                }
                else if (record.summary.matched && record.summary.failed > 0)
                {
                    verdict = "red";
                }
                else if (!record.summary.matched || record.summary.total <= 0)
                {
                    verdict = "inconclusive"; // no summary, or a pattern that matched 0 cases: never green
                }
            }
            if (verdict == "green" && (status != "succeeded" || !all_rounds_ran))
            {
                verdict = "inconclusive";
            }
            // Under an override, each round
            // must prove the job's backend, as in a full job.
            for (const auto& run : runs)
            {
                if (const auto check = BuildStorage::check_banner(ctx.storage, run.full_log_text); !check.ok)
                {
                    const std::string before = verdict;
                    verdict = BuildStorage::gate_verdict_with_banner(verdict, check);
                    if (verdict != before)
                    {
                        append_line_to_job_log(log_path, "Kaarne: STORAGE PROVENANCE: " + check.reason + " -- verdict " + before + " -> " + verdict + "\n");
                    }
                }
            }

            nlohmann::json summary_json{{"tail", last_tail}, {"phases", gate_phase_records_json(records)}, {"gateLockTaken", true},
                {"queueWaitSec", std::round(lock_wait_sec * 10.0) / 10.0}, {"runSec", std::round(run_total_sec * 10.0) / 10.0},
                {"rounds", static_cast<int>(round_records.size())}};
            for (const auto& [key, value] : scope_summary.items())
            {
                summary_json[key] = value;
            }
            add_watchdog_summary(summary_json, records);
            add_memory_summary(summary_json, records);
            if (!reason.empty())
            {
                summary_json["reason"] = reason;
            }
            if (BuildStorage::records_provenance(ctx.storage))
            {
                std::string all_logs;
                for (const auto& run : runs)
                {
                    all_logs += run.full_log_text + "\n";
                }
                summary_json["storage"] = BuildStorage::summary_json(ctx.storage, all_logs, /*test_phase_ran=*/true);
                BuildStorage::add_pg_clusters_summary(summary_json, all_logs);
            }
            {
                std::vector<std::string> doctest_lines;
                bool structured = false;
                for (const auto& run : runs)
                {
                    structured = structured || run.summary_structured;
                    doctest_lines.insert(doctest_lines.end(), run.doctest_lines.begin(), run.doctest_lines.end());
                }
                if (structured)
                {
                    summary_json["doctestLines"] = doctest_lines;
                }
            }
            // A canceller in another process may already have closed the row.
            if (auto row = write_queue->submit([&](Storage::Database& db) { return Storage::get_build_job(db, ctx.job_id); }).get();
                row.has_value() && row->has_value() && (*row)->status != "running")
            {
                status = (*row)->status == "orphaned" ? std::string("orphaned") : std::string("cancelled");
            }
            (void)write_queue
                ->submit([&](Storage::Database& db) { return Storage::finish_build_job(db, ctx.job_id, status, exit_code, row_summary_dump(summary_json)); })
                .get();
            (void)write_queue->submit([&](Storage::Database& db) { return Storage::set_build_job_verdict(db, ctx.job_id, verdict); }).get();

            ctx.gate_hold = nullptr;
            gate_hold.release();
            release_job_slot(ctx.job_class, ctx.scheduler_key);
            finish_build_job_bookkeeping(write_queue, ctx, status, exit_code, log_path, verdict, cancelled ? entry->cancel_reason : std::string());
        }

        // ------------------------------------------------------------------
        // `build action=webtest`. The profile's webTest.command runs on the
        // caller's own worktree through the SAME job machinery (row, log, live
        // handle, cancel, notifications) but none of the gate machinery: no
        // launcher, no ENV RULE scratch roots, no canary, no etiquette wait, no
        // gate lock or ticket, no attestation, no rerun chain.
        // ------------------------------------------------------------------

        // The configured line goes through the platform's shell so PATH/PATHEXT
        // resolve `node` the way a developer's shell does (a `node.cmd` shim
        // included); the line itself is verbatim. The host switch is keyed on
        // Platform::platform_name() (the build.json "platforms" key), not on an
        // OS macro: the platform lint (tests/platform_lint_test.cpp) keeps OS
        // tokens out of this file. POSIX keeps the command_line host, which
        // already is `/bin/sh -c "<line>"` (windows_cmd_shim there would exec
        // the whole line as a program name).
        [[nodiscard]] Platform::CommandSpec web_test_command_spec(const std::string& line)
        {
            Platform::CommandSpec spec = Platform::CommandSpec::from_command_line(line);
            if (std::string_view(Platform::platform_name()) == "windows")
            {
                spec.host = Platform::CommandHost::windows_cmd_shim;
            }
            return spec;
        }

        // ------------------------------------------------------------------
        // A plain webtest that runs ONE
        // test file and/or a test-name pattern. The call validates both before
        // any row exists; the run builds an ARGUMENT LIST (never a shell string)
        // from the profile's own `node --test ...` line with its glob dropped.
        // ------------------------------------------------------------------

        // The only characters a file path may hold: letters, digits, `_ . - /` (and `\`, folded to `/` first; `:` only
        // as the drive colon of an absolute path inside the worktree). No glob, no quote, no space, no shell character.
        [[nodiscard]] bool web_test_file_chars_ok(std::string_view text)
        {
            return !text.empty() && std::all_of(text.begin(), text.end(), [](char c) {
                return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '.' || c == '-' ||
                       c == '/' || c == '\\' || c == ':';
            });
        }

        // A name pattern is a plain word/phrase: letters, digits, space and `_ - . , : / + @ # *`. Nothing the shells
        // or cmd.exe treat specially (no quote, `$`, backtick, `;`, `&`, `|`, `<`, `>`, `^`, `%`, `!`, parentheses,
        // backslash), and it cannot start with `-` (it is the value of `--test-name-pattern=`, never a flag).
        constexpr std::size_t kWebTestPatternMaxChars = 200;
        [[nodiscard]] bool web_test_pattern_chars_ok(std::string_view text)
        {
            return !text.empty() && text.size() <= kWebTestPatternMaxChars && text.front() != '-' &&
                   std::all_of(text.begin(), text.end(), [](char c) {
                       return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == ' ' || c == '_' ||
                              c == '-' || c == '.' || c == ',' || c == ':' || c == '/' || c == '+' || c == '@' || c == '#' || c == '*';
                   });
        }

        [[nodiscard]] bool web_test_rule_covers(std::string_view rel, std::string_view rule)
        {
            while (rule.size() > 1 && (rule.back() == '/' || rule.back() == '\\'))
            {
                rule.remove_suffix(1);
            }
            while (rule.starts_with("./"))
            {
                rule.remove_prefix(2);
            }
            if (rule.empty())
            {
                return false;
            }
            return rel == rule || (rel.size() > rule.size() && rel.starts_with(rule) && rel[rule.size()] == '/');
        }

        // The call's check of `file`: the normalized repo-relative path ('/'), or the reason it is refused. It must be a
        // plain relative path (an absolute one only when it lies inside `working_path`), no `..`, no glob, under one of
        // the profile's webTest.paths and no webTest.exclude entry, and an existing regular file inside the worktree.
        [[nodiscard]] std::expected<std::string, std::string> validate_web_test_file(
            std::string_view raw, const std::filesystem::path& working_path, const kaarne::Build::BuildProfileWebTest& web)
        {
            if (raw.empty())
            {
                return std::unexpected("`file` must not be empty");
            }
            if (raw.size() > 260)
            {
                return std::unexpected("`file` is longer than 260 characters");
            }
            if (!web_test_file_chars_ok(raw))
            {
                return std::unexpected("`file` may hold only letters, digits and `_ . - /` -- no glob, quote, space or shell character, "
                                       "and no pattern (one file, under the profile's webTest.paths)");
            }
            std::string path(raw);
            std::replace(path.begin(), path.end(), '\\', '/');
            const bool absolute = path.front() == '/' || (path.size() >= 2 && path[1] == ':');
            if (!absolute && path.find(':') != std::string::npos)
            {
                return std::unexpected("`file` holds a `:` that is not a drive colon");
            }
            {
                std::string segment;
                std::stringstream parts(path);
                while (std::getline(parts, segment, '/'))
                {
                    if (segment == "..")
                    {
                        return std::unexpected("`file` must not contain `..`");
                    }
                }
            }
            std::string rel = path;
            if (absolute)
            {
                const std::filesystem::path root = working_path.lexically_normal();
                const std::filesystem::path under = kaarne::path_from_utf8(path).lexically_normal().lexically_relative(root);
                if (under.empty() || under.native().starts_with(std::filesystem::path("..").native()))
                {
                    return std::unexpected("`file` is an absolute path outside the worktree (give it relative to the worktree root, e.g. "
                                           "web/foo.test.mjs)");
                }
                rel = kaarne::utf8_string(under);
                std::replace(rel.begin(), rel.end(), '\\', '/');
            }
            // Fold `./` and refuse empty segments (`a//b`), a leading `-` (it would read as a node flag).
            while (rel.starts_with("./"))
            {
                rel.erase(0, 2);
            }
            if (rel.empty() || rel.front() == '-' || rel.front() == '/' || rel.find("//") != std::string::npos || rel.back() == '/' ||
                rel.find("/./") != std::string::npos)
            {
                return std::unexpected("`file` is not a plain relative path to one file");
            }
            const auto covers = [&rel](const std::vector<std::string>& rules) {
                return std::any_of(rules.begin(), rules.end(), [&rel](const std::string& rule) { return web_test_rule_covers(rel, rule); });
            };
            if (!covers(web.paths))
            {
                return std::unexpected("`file` \"" + rel + "\" is not under the profile's webTest.paths");
            }
            if (covers(web.exclude))
            {
                return std::unexpected("`file` \"" + rel + "\" is under an entry of the profile's webTest.exclude");
            }
            std::error_code ec;
            const std::filesystem::path full = working_path / kaarne::path_from_utf8(rel);
            if (!std::filesystem::is_regular_file(full, ec) || ec)
            {
                return std::unexpected("`file` \"" + rel + "\" is not an existing file in the worktree");
            }
            // A link inside web/ must not lead out of the worktree.
            const std::filesystem::path real_root = std::filesystem::weakly_canonical(working_path, ec);
            const std::filesystem::path real_file = std::filesystem::weakly_canonical(full, ec);
            const std::filesystem::path inside = ec ? std::filesystem::path{} : real_file.lexically_relative(real_root);
            if (ec || inside.empty() || inside.native().starts_with(std::filesystem::path("..").native()))
            {
                return std::unexpected("`file` \"" + rel + "\" resolves outside the worktree");
            }
            return rel;
        }

        // The profile's webTest.command as an argument list for a partial run: the line split like a command line,
        // its glob words dropped. Empty (with `why`) when the line is not a plain `node ... --test ...` whose only
        // positional arguments are globs -- then there is nothing safe to substitute the one file into.
        [[nodiscard]] std::vector<std::string> web_test_partial_argv(const std::string& command, std::string& why)
        {
            std::vector<std::string> words = Platform::split_windows_command_line(command);
            if (words.empty() || (words.front() != "node" && words.front() != "node.exe") ||
                std::find(words.begin() + 1, words.end(), "--test") == words.end())
            {
                why = "the profile's webTest.command is not a `node --test ...` line, so one file or pattern cannot be derived from it";
                return {};
            }
            std::vector<std::string> out{words.front()};
            for (std::size_t i = 1; i < words.size(); ++i)
            {
                const std::string& word = words[i];
                if (word.find_first_of("*?[{") != std::string::npos)
                {
                    continue; // the suite glob this run replaces
                }
                if (!word.starts_with("-"))
                {
                    why = "the profile's webTest.command has a positional argument \"" + word +
                        "\" that is not a glob (use `--opt=value` spellings); one file or pattern cannot be derived from it";
                    return {};
                }
                out.push_back(word);
            }
            return out;
        }

        // The spec of a partial run: program + arguments, never a shell line. Windows starts it through the cmd.exe
        // shim (a `node.cmd` on PATH resolves like the profile's own line does); the shim writes each element quoted.
        [[nodiscard]] Platform::CommandSpec web_test_partial_command_spec(const std::vector<std::string>& argv, const WebTestScope& scope)
        {
            Platform::CommandSpec spec;
            spec.program = argv.front();
            for (std::size_t i = 1; i < argv.size(); ++i)
            {
                spec.args.emplace_back(argv[i]);
            }
            if (!scope.pattern.empty())
            {
                spec.args.emplace_back("--test-name-pattern=" + scope.pattern);
            }
            if (!scope.file.empty())
            {
                spec.args.emplace_back(scope.file);
            }
            spec.host = std::string_view(Platform::platform_name()) == "windows" ? Platform::CommandHost::windows_cmd_shim : Platform::CommandHost::direct;
            return spec;
        }

        // What the job log's banner and `summary` say a partial run is: "file=<f> pattern=<p>".
        [[nodiscard]] std::string web_test_partial_label(const WebTestScope& scope)
        {
            std::string label;
            if (!scope.file.empty())
            {
                label += "file=" + scope.file;
            }
            if (!scope.pattern.empty())
            {
                label += std::string(label.empty() ? "" : " ") + "pattern=" + scope.pattern;
            }
            return label;
        }

        // The commit limit a web
        // test RUN (never the node probe) asks its tree to run under: the
        // profile's webTest / webTest.browser values, else the PROVISIONAL
        // defaults (BuildProfile.hpp). 0 MB = that limit is not set.
        [[nodiscard]] Platform::ProcessMemoryLimit web_step_memory_limit(const kaarne::Build::BuildProfileWebTest& web, bool browser)
        {
            const kaarne::Build::WebTestMemoryLimitMb mb = kaarne::Build::resolve_web_test_memory_limit(web, browser);
            return Platform::ProcessMemoryLimit{.process_bytes = static_cast<std::uint64_t>(mb.process_mb) * 1024ULL * 1024ULL,
                .job_bytes = static_cast<std::uint64_t>(mb.job_mb) * 1024ULL * 1024ULL};
        }

        // What the webtest child (the probe and the run) must NOT inherit: the
        // daemon's own identity (URL, token, agent session id, as for every
        // build job) and the daemon's KAARNE_* storage roots. The run gets no
        // scratch environment (that is the gate's, build_job_environment), so
        // without this it would see whatever roots the daemon process happens
        // to run under -- the real home in production, a job's own scratch
        // tree when the daemon is itself a test run (a `kaarne-job-*` home the
        // job would then read and write after it is deleted). A web test has
        // no business with Kaarne's state; a profile `env` entry can still set
        // any of these deliberately (the overrides apply after the removals).
        [[nodiscard]] std::vector<std::string> web_test_env_removals()
        {
            return {"KAARNE_DAEMON_URL", "KAARNE_DAEMON_TOKEN", "KAARNE_AGENT_SESSION_ID", "KAARNE_HOME", "KAARNE_PROJECT_ROOT",
                "KAARNE_REPO_ROOT", "KAARNE_WORKTREES_ROOT", "KAARNE_BUILD_ROOT", "KAARNE_CACHE_ROOT", "KAARNE_QUICK_CHAT_ROOT"};
        }

        struct NodeProbe
        {
            bool found = false;
            std::string version; // "v24.1.0"
            int major = 0;
            std::string detail; // what the probe saw, for the log
        };

        // `node --version`, bounded (15 s), killed by handle when it hangs.
        [[nodiscard]] NodeProbe probe_node_version(
            const std::filesystem::path& working_dir, const std::vector<std::pair<std::string, std::string>>& env_overrides)
        {
            NodeProbe probe;
            Platform::CommandSpec spec = web_test_command_spec("node --version");
            spec.cwd = working_dir;
            spec.env_overrides = env_overrides;
            spec.env_removals = web_test_env_removals();
            auto process = Orchestrator::AgentProcess::spawn(spec, /*session_id_for_log=*/"web-node-probe",
                /*supports_control_request_interrupt=*/false);
            if (!process)
            {
                probe.detail = "could not run `node --version`: " + process.error().message;
                return probe;
            }
            std::string output;
            std::optional<int> exit_code;
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(15);
            for (;;)
            {
                exit_code = (*process)->wait(200);
                output += (*process)->read_output();
                if (exit_code.has_value())
                {
                    output += (*process)->read_output();
                    break;
                }
                if (std::chrono::steady_clock::now() > deadline)
                {
                    (*process)->kill();
                    (void)(*process)->wait(5000);
                    probe.detail = "`node --version` did not answer within 15 s";
                    return probe;
                }
            }
            while (!output.empty() && (output.back() == '\n' || output.back() == '\r' || output.back() == ' '))
            {
                output.pop_back();
            }
            probe.detail = "`node --version` exit " + std::to_string(*exit_code) + ": " + output.substr(0, 200);
            static const std::regex version_re(R"(v?(\d+)\.(\d+)\.(\d+))");
            std::smatch match;
            if (*exit_code == 0 && std::regex_search(output, match, version_re))
            {
                probe.found = true;
                probe.major = std::stoi(match[1].str());
                probe.version = "v" + match[1].str() + "." + match[2].str() + "." + match[3].str();
            }
            return probe;
        }

        // What the spec reporter printed. Totals lines are the unindented
        // `<marker> <key> <number>` lines (the marker -- U+2139 for the spec
        // reporter, `#` for TAP -- is whatever precedes the first letter); the
        // LAST one per key wins.
        struct WebTestParse
        {
            std::map<std::string, std::string> value;
            std::map<std::string, std::string> line;
            std::vector<std::string> failing_tests;
            std::vector<std::string> excerpt;

            [[nodiscard]] bool conclusive() const { return value.contains("tests") && value.contains("fail"); }
            [[nodiscard]] int count(const std::string& key) const
            {
                const auto it = value.find(key);
                return it == value.end() ? 0 : static_cast<int>(std::strtol(it->second.c_str(), nullptr, 10));
            }
        };

        constexpr std::string_view kWebFailMark = "\xE2\x9C\x96"; // U+2716, the spec reporter's failure marker
        constexpr std::size_t kWebExcerptMaxLines = 40;
        constexpr std::size_t kWebExcerptMaxBytes = 4096;
        constexpr std::size_t kWebFailingTestsMax = 50;

        [[nodiscard]] WebTestParse parse_web_test_output(const std::string& text)
        {
            static const std::regex totals_re(R"(^([a-z_]+)\s+(\d+(?:\.\d+)?)\s*$)");
            static const std::regex duration_re(R"(\s*\(\d+(?:\.\d+)?m?s\)\s*$)");
            static const std::array<std::string_view, 8> keys{"tests", "suites", "pass", "fail", "cancelled", "skipped", "todo", "duration_ms"};

            std::vector<std::string> lines;
            {
                std::string current;
                for (const char c : text)
                {
                    if (c == '\n')
                    {
                        lines.push_back(std::move(current));
                        current.clear();
                    }
                    else if (c != '\r')
                    {
                        current.push_back(c);
                    }
                }
                if (!current.empty())
                {
                    lines.push_back(std::move(current));
                }
            }

            WebTestParse out;
            std::optional<std::size_t> failing_section;
            std::optional<std::size_t> first_failure;
            for (std::size_t i = 0; i < lines.size(); ++i)
            {
                const std::string& raw = lines[i];
                if (raw.empty())
                {
                    continue;
                }
                if (raw[0] != ' ' && raw[0] != '\t')
                {
                    std::size_t p = 0;
                    while (p < raw.size() && !((raw[p] >= 'a' && raw[p] <= 'z') || (raw[p] >= 'A' && raw[p] <= 'Z')))
                    {
                        ++p;
                    }
                    const std::string rest = raw.substr(p);
                    std::smatch match;
                    if (std::regex_match(rest, match, totals_re) &&
                        std::find(keys.begin(), keys.end(), std::string_view(match[1].str())) != keys.end())
                    {
                        out.value[match[1].str()] = match[2].str();
                        out.line[match[1].str()] = raw;
                        continue;
                    }
                }
                std::string_view trimmed(raw);
                while (!trimmed.empty() && (trimmed.front() == ' ' || trimmed.front() == '\t'))
                {
                    trimmed.remove_prefix(1);
                }
                if (!trimmed.starts_with(kWebFailMark))
                {
                    continue;
                }
                first_failure = first_failure.value_or(i);
                std::string name(trimmed.substr(kWebFailMark.size()));
                while (!name.empty() && name.front() == ' ')
                {
                    name.erase(name.begin());
                }
                if (name.starts_with("failing tests"))
                {
                    failing_section = failing_section.value_or(i);
                    continue;
                }
                name = std::regex_replace(name, duration_re, "");
                if (const auto hash = name.find(" # "); hash != std::string::npos)
                {
                    name.erase(hash);
                }
                if (!name.empty() && out.failing_tests.size() < kWebFailingTestsMax &&
                    std::find(out.failing_tests.begin(), out.failing_tests.end(), name) == out.failing_tests.end())
                {
                    out.failing_tests.push_back(std::move(name));
                }
            }
            if (const auto start = failing_section ? failing_section : first_failure)
            {
                std::size_t bytes = 0;
                for (std::size_t i = *start; i < lines.size() && out.excerpt.size() < kWebExcerptMaxLines; ++i)
                {
                    bytes += lines[i].size() + 1;
                    if (bytes > kWebExcerptMaxBytes)
                    {
                        break;
                    }
                    out.excerpt.push_back(lines[i]);
                }
            }
            return out;
        }

        // green = exit 0, tests > 0, fail = 0, cancelled = 0; any other parsed
        // run is red; no totals is inconclusive. No rerun chain.
        [[nodiscard]] std::string web_test_verdict(const WebTestParse& parse, const RunToCompletionResult& run)
        {
            if (!parse.conclusive())
            {
                return "inconclusive";
            }
            const bool green = run.status == "succeeded" && run.exit_code == 0 && parse.count("tests") > 0 && parse.count("fail") == 0 &&
                parse.count("cancelled") == 0;
            return green ? "green" : "red";
        }

        // per-scenario counts of a browser run, from the spec
        // reporter's column-0 result lines (node >= 22 prints each file's
        // top-level tests unindented): U+2714 pass, U+2716 fail, U+FE63 skip
        // (`name (1.2ms) # <skip reason>`). Indented lines are subtests and the
        // U+25B6 parent headers are not results; everything from the
        // `failing tests:` block on repeats earlier lines and is not counted.
        // The same name in several files (or runs) aggregates. `browser_
        // missing`: nothing passed or failed and a scenario was skipped with
        // web/tools/browser.mjs's "no browser found" -- the job then fails
        // with reason browser-missing instead of a vacuous verdict.
        constexpr std::string_view kWebPassMark = "\xE2\x9C\x94"; // U+2714
        constexpr std::string_view kWebSkipMark = "\xEF\xB9\xA3"; // U+FE63
        constexpr std::string_view kNoBrowserSkipReason = "no browser found";

    } // namespace

    namespace detail
    {
        BrowserScenarioParse parse_browser_scenarios(const std::string& text)
        {
            static const std::regex result_re(R"(^(.*?) \(\d+(?:\.\d+)?m?s\)(?: # (.*))?$)");
            BrowserScenarioParse out;
            std::unordered_map<std::string, bool> omitted_seen; // name past the cap -> has a failure
            std::size_t start = 0;
            while (start < text.size())
            {
                std::size_t end = text.find('\n', start);
                if (end == std::string::npos)
                {
                    end = text.size();
                }
                std::string line = text.substr(start, end - start);
                start = end + 1;
                if (!line.empty() && line.back() == '\r')
                {
                    line.pop_back();
                }
                int kind = -1; // 0 pass, 1 fail, 2 skip
                std::string_view rest(line);
                for (const auto& [mark, k] : {std::pair{kWebPassMark, 0}, std::pair{kWebFailMark, 1}, std::pair{kWebSkipMark, 2}})
                {
                    if (rest.starts_with(mark))
                    {
                        kind = k;
                        rest.remove_prefix(mark.size());
                        break;
                    }
                }
                if (kind < 0)
                {
                    continue;
                }
                while (!rest.empty() && rest.front() == ' ')
                {
                    rest.remove_prefix(1);
                }
                if (kind == 1 && rest.starts_with("failing tests"))
                {
                    break;
                }
                std::string name(rest);
                std::string reason;
                std::smatch match;
                if (std::regex_match(name, match, result_re))
                {
                    reason = match[2].str();
                    name = match[1].str();
                }
                if (name.empty())
                {
                    continue;
                }
                if (kind == 2 && reason.find(kNoBrowserSkipReason) != std::string::npos)
                {
                    out.no_browser_skip = true;
                }
                auto it = std::find_if(out.scenarios.begin(), out.scenarios.end(), [&](const BrowserScenario& s) { return s.name == name; });
                if (it == out.scenarios.end())
                {
                    // Not kept as a row (a name past the cap, or one already
                    // counted as omitted): tallied, never dropped silently.
                    if (out.scenarios.size() >= kBrowserScenariosMax || omitted_seen.contains(name))
                    {
                        const auto [slot, fresh] = omitted_seen.try_emplace(name, false);
                        if (fresh)
                        {
                            ++out.total;
                            ++out.omitted;
                        }
                        if (kind == 1 && !slot->second)
                        {
                            slot->second = true;
                            ++out.omitted_failing;
                        }
                        continue;
                    }
                    out.scenarios.push_back(BrowserScenario{.name = name});
                    it = std::prev(out.scenarios.end());
                    ++out.total;
                }
                (kind == 0 ? it->pass : kind == 1 ? it->fail : it->skipped) += 1;
            }
            return out;
        }

        std::optional<int> parse_teardown_survivors(const std::string& text)
        {
            constexpr std::string_view kPrefix = "browserTouched: teardown survivors: ";
            std::optional<int> found;
            std::size_t start = 0;
            while (start < text.size())
            {
                std::size_t end = text.find('\n', start);
                if (end == std::string::npos)
                {
                    end = text.size();
                }
                std::string_view line(text.data() + start, end - start);
                start = end + 1;
                if (!line.empty() && line.back() == '\r')
                {
                    line.remove_suffix(1);
                }
                if (!line.starts_with(kPrefix))
                {
                    continue;
                }
                const std::string_view digits = line.substr(kPrefix.size());
                int value = 0;
                const auto [ptr, ec] = std::from_chars(digits.data(), digits.data() + digits.size(), value);
                if (ec == std::errc() && ptr == digits.data() + digits.size() && !digits.empty())
                {
                    found = value;
                }
            }
            return found;
        }

        nlohmann::json browser_scenarios_summary(const BrowserScenarioParse& parse)
        {
            nlohmann::json list = nlohmann::json::array();
            for (const BrowserScenario& scenario : parse.scenarios)
            {
                list.push_back(nlohmann::json{{"name", scenario.name}, {"pass", scenario.pass}, {"fail", scenario.fail}, {"skipped", scenario.skipped}});
            }
            nlohmann::json out{{"scenarios", std::move(list)}, {"scenariosTotal", parse.total}, {"scenariosTruncated", parse.omitted > 0}};
            if (parse.omitted > 0)
            {
                out["scenariosOmitted"] = parse.omitted;
                out["scenariosOmittedFailing"] = parse.omitted_failing;
            }
            return out;
        }
    } // namespace detail

    namespace
    {

        // The web half of gate attestation, beside record_build_job_
        // attestation: a finished TOP-LEVEL `webtest` job records ONE
        // gate_attestation row with scope="web" for (ctx.session_id,
        // ctx.head_sha) when ALL of these hold: the verdict is green; the job
        // has an owning session; head_sha is a full sha; the worktree HEAD
        // still equals head_sha (the tested tree may otherwise not be its);
        // the primary checkout resolves (MergeAdmission's KAARNE_PROJECT_ROOT,
        // the same resolution merge admission uses) and so does its
        // HEAD; and classify_web_only(primary, primary HEAD, head_sha) says
        // web-only. base_sha = that primary HEAD; cases_total = the node
        // `tests` total. Otherwise no row, and the returned string ("skipped:
        // <reason>") lands on the job's own summary as `attestation`, so a
        // Verifier learns "this needs a full gate" seconds in, not at the
        // merge. The job's status and verdict are NEVER changed by this.
        // Runs on the job thread: never dispatch_mutex_, never the registry;
        // git through run_git_bounded (classify_web_only's own deadline), the
        // one write through write_queue->submit(...).get().
        [[nodiscard]] std::string record_web_test_attestation(Storage::WriteQueue* write_queue, const BuildJobSpawnContext& ctx,
            const RunToCompletionResult& run, const std::string& verdict, const WebTestParse& parse)
        {
            if (!ctx.attempt_of.empty() || ctx.action != "webtest")
            {
                return "not applicable";
            }
            // A browser run is advisory -- it
            // records a verdict and never a gate attestation.
            if (ctx.web_scope.browser)
            {
                return std::string(kBrowserAttestationNotApplicable);
            }
            // One file or a name pattern says nothing about the rest of the suite -- never an attestation.
            if (ctx.web_scope.partial())
            {
                return "not applicable: a partial run (" + web_test_partial_label(ctx.web_scope) +
                    ") never records a web attestation -- run the whole suite for one";
            }
            if (verdict != "green" || run.status != "succeeded")
            {
                return "skipped: the web tests did not end green (status " + run.status + ", verdict " +
                    (verdict.empty() ? std::string("none") : verdict) + ")";
            }
            if (ctx.session_id.empty())
            {
                return "skipped: no owning session";
            }
            if (!Storage::is_full_commit_sha(ctx.head_sha))
            {
                return "skipped: no resolvable head_sha";
            }
            auto head_now = Orchestrator::resolve_commit(ctx.working_dir, "HEAD");
            if (!head_now || lowercase_ascii(*head_now) != lowercase_ascii(ctx.head_sha))
            {
                return "skipped: worktree HEAD moved while the job ran";
            }
            auto primary = merge_admission_primary_checkout();
            if (!primary)
            {
                return "skipped: " + primary.error() + " -- no web attestation without a primary tip to classify against";
            }
            auto primary_head = Orchestrator::resolve_commit(*primary, "HEAD");
            if (!primary_head || !Storage::is_full_commit_sha(*primary_head))
            {
                return "skipped: the primary checkout's HEAD did not resolve (" +
                    (primary_head ? "\"" + *primary_head + "\"" : primary_head.error().message) + ")";
            }
            const WebOnlyClassification classified = classify_web_only(*primary, *primary_head, ctx.head_sha);
            if (!classified.web_only)
            {
                return "skipped: " + classified.reason;
            }
            const Storage::GateAttestationDraft draft{
                .session_id = ctx.session_id,
                .commit_sha = ctx.head_sha,
                .source = "build_job",
                .log_path = run.log_path,
                .cases_total = static_cast<std::int64_t>(parse.count("tests")),
                .cases_failed = 0,
                .repo_id = ctx.repo_id,
                .build_job_id = ctx.job_id,
                .scope = "web",
                .base_sha = classified.tip_sha,
            };
            auto created = write_queue->submit([&](Storage::Database& db) { return create_gate_attestation_and_wake(db, draft); }).get();
            if (!created)
            {
                std::cerr << "Kaarne: build job " << ctx.job_id << " (webtest) is green but its web attestation write failed: "
                          << created.error().message << std::endl;
                return "failed: " + created.error().message;
            }
            // The change row (+ a Verifier's review). Best-effort.
            (void)record_gated_change_best_effort(*write_queue,
                GatedChangeRequest{.session_id = ctx.session_id,
                    .head_sha = ctx.head_sha,
                    .attestation_id = *created,
                    .base_sha = classified.tip_sha,
                    .origin_kind = ctx.origin_kind,
                    .origin_id = ctx.origin_id,
                    .repo_id = ctx.repo_id,
                    .working_dir = ctx.working_dir});
            return "attested " + *created + " (scope web, base " + classified.tip_sha.substr(0, 12) + ")";
        }

        // How many NAMED tests passed in a spec-reporter log: the U+2714 result lines (any indent) whose
        // name is not a test FILE (`web\x.test.mjs (49ms)`). Node counts a file whose tests all missed
        // `--test-name-pattern` (or a file with no tests) as one passing "test" -- `tests 1 / pass 1` for a run that
        // ran nothing. A partial run is only green when at least one named test passed.
        [[nodiscard]] int web_test_named_pass_count(const std::string& text)
        {
            int count = 0;
            std::istringstream in(text);
            std::string raw;
            while (std::getline(in, raw))
            {
                std::string_view line(raw);
                while (!line.empty() && (line.front() == ' ' || line.front() == '\t'))
                {
                    line.remove_prefix(1);
                }
                if (!line.starts_with(kWebPassMark))
                {
                    continue;
                }
                line.remove_prefix(kWebPassMark.size());
                while (!line.empty() && line.front() == ' ')
                {
                    line.remove_prefix(1);
                }
                while (!line.empty() && (line.back() == '\r' || line.back() == ' '))
                {
                    line.remove_suffix(1);
                }
                if (const auto paren = line.rfind(" ("); paren != std::string_view::npos && line.back() == ')')
                {
                    line = line.substr(0, paren);
                }
                bool is_file = false;
                for (const std::string_view ext : {".mjs", ".js", ".cjs", ".ts", ".mts", ".cts"})
                {
                    is_file = is_file || line.ends_with(ext);
                }
                if (!is_file && !line.empty())
                {
                    ++count;
                }
            }
            return count;
        }

        void run_web_test_job(Storage::WriteQueue* write_queue, BuildJobSpawnContext ctx)
        {
            const auto release_slot = [&ctx]() { release_job_slot(ctx.job_class, ctx.scheduler_key); };
            // scope="browser": the summary fields every browser
            // job carries (scope, the clamped repeat or null when none was
            // given, the screenshot dir beside the log, the advisory note).
            const std::filesystem::path shot_dir =
                browser_screenshot_dir_for_log(build_job_log_dir(ctx.working_dir) / kaarne::path_from_utf8(ctx.job_id + ".log"));
            // peakBrowserProcesses /
            // peakTreeProcesses / footprintSamples -- 0 until the run is
            // sampled (a job that fails before its spawn keeps the 0s); a
            // plain webtest carries peakBrowserProcesses null (never sampled).
            nlohmann::json browser_fields = nlohmann::json{{"peakBrowserProcesses", nullptr}};
            if (ctx.web_scope.partial())
            {
                // The summary echoes the partial scope (file / pattern, null when not given).
                browser_fields["partial"] = true;
                browser_fields["file"] = ctx.web_scope.file.empty() ? nlohmann::json(nullptr) : nlohmann::json(ctx.web_scope.file);
                browser_fields["pattern"] = ctx.web_scope.pattern.empty() ? nlohmann::json(nullptr) : nlohmann::json(ctx.web_scope.pattern);
            }
            if (ctx.web_scope.browser)
            {
                browser_fields = nlohmann::json{
                    {"scope", "browser"},
                    {"repeat", ctx.web_scope.repeat.has_value() ? nlohmann::json(*ctx.web_scope.repeat) : nlohmann::json(nullptr)},
                    {"all", ctx.web_scope.all},
                    {"screenshotDir", kaarne::utf8_string(shot_dir)},
                    {"attestation", std::string(kBrowserAttestationNotApplicable)},
                    {"peakBrowserProcesses", 0},
                    {"peakTreeProcesses", 0},
                    {"footprintSamples", 0},
                };
            }
            // Row 'queued' -> 'failed' without ever spawning the tests: a
            // log with the reason, the row running for an instant, then closed.
            const auto fail_before_spawn = [&](const std::string& reason, const std::string& why, const std::string& node_version) {
                std::cerr << "Kaarne: build job " << ctx.job_id << " (webtest) failed: " << why << std::endl;
                std::error_code dir_ec;
                const std::filesystem::path log_dir = build_job_log_dir(ctx.working_dir);
                std::filesystem::create_directories(log_dir, dir_ec);
                const std::filesystem::path log_path = log_dir / (ctx.job_id + ".log");
                const std::string log_path_str = kaarne::utf8_string(log_path);
                {
                    std::ofstream log(log_path, std::ios::trunc | std::ios::binary);
                    log << "Kaarne: webtest " << reason << ": " << why << "\n";
                }
                nlohmann::json summary{{"tail", nlohmann::json::array({"Kaarne: webtest " + reason + ": " + why})}, {"reason", reason}};
                if (!node_version.empty())
                {
                    summary["nodeVersion"] = node_version;
                }
                summary.update(browser_fields);
                const auto started = write_queue->submit([&](Storage::Database& db) {
                    return Storage::start_build_job_running(db, ctx.job_id, std::nullopt, std::string{}, log_path_str);
                }).get();
                if (started.has_value() && !*started)
                {
                    // A canceller closed the queued row -- it is
                    // theirs; nothing ran. Same as an abandoned wait below.
                    release_slot();
                    return;
                }
                (void)write_queue->submit([&](Storage::Database& db) {
                    return Storage::finish_build_job(db, ctx.job_id, "failed", std::nullopt, row_summary_dump(summary));
                }).get();
                release_slot();
                finish_build_job_bookkeeping(write_queue, ctx, "failed", -1, log_path_str, "none", std::string());
            };

            if (!ctx.web_test.has_value() || ctx.web_test->command.empty())
            {
                fail_before_spawn("no-web-test-profile", "the worktree's build profile has no webTest block (or an empty command)", "");
                return;
            }
            const kaarne::Build::BuildProfileWebTest& web = *ctx.web_test;
            // The browser scope runs webTest.browser's command
            // (never the unit command) under its own timeout. A queued row
            // whose profile lost the block since (a restart) fails here.
            if (ctx.web_scope.browser && (!web.browser.has_value() || web.browser->command.empty()))
            {
                fail_before_spawn("no-browser-profile", "the worktree's build profile has no webTest.browser block (or an empty command)", "");
                return;
            }
            const std::string& run_command = ctx.web_scope.browser ? web.browser->command : web.command;
            const int run_timeout_sec = ctx.web_scope.browser ? web.browser->timeoutSec : web.timeoutSec;
            // A partial run (one file / a name pattern): the profile's own `node --test` line with its
            // glob dropped, as an argument list. Re-derived here (a restart re-enqueues from the row), refused before
            // any spawn when the row's text or the profile no longer allows it.
            std::vector<std::string> partial_argv;
            if (ctx.web_scope.partial())
            {
                std::string why;
                const bool file_ok = ctx.web_scope.file.empty() || web_test_file_chars_ok(ctx.web_scope.file);
                const bool pattern_ok = ctx.web_scope.pattern.empty() || web_test_pattern_chars_ok(ctx.web_scope.pattern);
                if (!file_ok || !pattern_ok)
                {
                    fail_before_spawn("invalid-partial", "the recorded file / pattern is not a plain file path / name pattern", "");
                    return;
                }
                partial_argv = web_test_partial_argv(run_command, why);
                if (partial_argv.empty())
                {
                    fail_before_spawn("no-partial-command", why, "");
                    return;
                }
            }

            // BUILD ETIQUETTE for
            // the browser bucket: with its bucket slot held, a browser job
            // stays 'queued' while a test binary runs anywhere on the machine,
            // re-checked every build_etiquette_poll_interval() (30 s); the
            // row's queueReason names it (build_job_queue_reason). The same
            // wait loop as a build/test job's, so a cancel wakes it at once.
            // A plain webtest never waits. Abandoned (cancelled, shutdown):
            // nothing ran, the row is the canceller's -- give the slot back.
            if (ctx.web_scope.browser &&
                wait_for_build_etiquette(write_queue, ctx, kBrowserWebtestEtiquetteAction) != GateWaitOutcome::Acquired)
            {
                release_slot();
                return;
            }

            // No Node, or one below the floor, fails the job.
            const NodeProbe node = probe_node_version(ctx.working_dir, ctx.web_test_env);
            if (!node.found)
            {
                fail_before_spawn("node-missing", "Node.js is not available on PATH (" + node.detail + ")", "");
                return;
            }
            if (node.major < web.minNodeMajor)
            {
                fail_before_spawn("node-too-old",
                    "Node " + node.version + " is older than the profile's minNodeMajor " + std::to_string(web.minNodeMajor) + " (found " +
                        node.version + ")",
                    node.version);
                return;
            }

            // The machine-wide web-test slot
            // (shared with the `web` phase of test/all/scoped jobs and with
            // other daemons), held until this function returns. The row stays
            // 'queued' while it waits and queueReason names the slot.
            // Abandoned (cancelled, shutdown): nothing ran, the row is the
            // canceller's -- give the scheduler slot back.
            Orchestrator::GateSlotHold web_slot;
            publish_gate_phase(ctx.job_id, "web-queued", "checking the machine-wide web-test slots", {});
            const GateWaitOutcome web_slot_outcome = wait_for_web_slot(write_queue, ctx, web_slot);
            Orchestrator::BuildJobRegistry::instance().clear_job_phase(ctx.job_id);
            if (web_slot_outcome != GateWaitOutcome::Acquired)
            {
                release_slot();
                return;
            }

            JobStepOptions options;
            options.finish_row = false;
            options.bare_env = true;
            options.bare_env_removals = web_test_env_removals();
            options.timeout_sec = run_timeout_sec;
            options.extra_env = ctx.web_test_env;
            if (ctx.web_scope.browser)
            {
                // REPEAT only when the caller gave one (the scenario keeps its
                // own default otherwise); SHOT_DIR always.
                std::error_code shot_ec;
                std::filesystem::create_directories(shot_dir, shot_ec);
                if (ctx.web_scope.repeat.has_value())
                {
                    options.extra_env.emplace_back("REPEAT", std::to_string(*ctx.web_scope.repeat));
                }
                // The new spelling only: the old twin was dropped once the two browser harness
                // files read KAARNE_SHOT_DIR / KAARNE_BROWSER_ALL.
                const auto hand_over = [&options](const std::string& suffix, const std::string& value) {
                    options.extra_env.emplace_back(brand_env_new_name(suffix), value);
                };
                hand_over("SHOT_DIR", kaarne::utf8_string(shot_dir));
                if (ctx.web_scope.all)
                {
                    hand_over("BROWSER_ALL", "1"); // browserTouched.mjs runs the whole set
                }
            }
            options.banner = std::string("Kaarne: webtest") + (ctx.web_scope.browser ? " scope=browser" : "") +
                (ctx.web_scope.partial() ? " PARTIAL (" + web_test_partial_label(ctx.web_scope) + ", never an attestation)" : std::string()) +
                " on node " + node.version + " (floor v" + std::to_string(web.minNodeMajor) + "), timeout " + std::to_string(run_timeout_sec) +
                " s: " + run_command;
            const auto on_started = [&ctx](const std::string& log_path) {
                notify_build_job_owner(ctx.notify, ctx.job_id,
                    build_job_notification_prefix(ctx.job_id) + "started exit=- log=" + log_path + " | action=" + ctx.action);
            };
            // The browser run's
            // whole tree (node, its per-file children, the headless browser)
            // starts below normal priority, and its footprint is sampled. The
            // node probe and the plain webtest keep the normal spawn.
            Platform::CommandSpec run_spec =
                ctx.web_scope.partial() ? web_test_partial_command_spec(partial_argv, ctx.web_scope) : web_test_command_spec(run_command);
            run_spec.memory_limit = web_step_memory_limit(web, ctx.web_scope.browser);
            BrowserFootprint footprint;
            if (ctx.web_scope.browser)
            {
                run_spec.priority = Platform::ProcessPriority::below_normal;
                options.footprint = &footprint;
            }
            RunToCompletionResult run = run_job_to_completion(write_queue, ctx.job_id, ctx.working_dir,
                std::move(run_spec), ctx.action, on_started, /*gate_hold=*/nullptr, /*check_canary=*/false, &options);
            web_slot.release(); // the node run is over: the verdict/summary work below needs no slot
            if (ctx.web_scope.browser)
            {
                browser_fields["peakBrowserProcesses"] = footprint.peak_browser;
                browser_fields["peakTreeProcesses"] = footprint.peak_tree;
                browser_fields["footprintSamples"] = footprint.samples;
            }

            const WebTestParse parse = parse_web_test_output(run.full_log_text);
            // A timeout / crash / cancel says nothing about the suite.
            bool has_verdict = run.reason.empty() && run.status != "cancelled";
            // A browser run where nothing passed or failed and a
            // scenario skipped for "no browser found" proves nothing: the job
            // fails with reason browser-missing and records no verdict.
            std::optional<detail::BrowserScenarioParse> scenarios;
            if (ctx.web_scope.browser)
            {
                scenarios = detail::parse_browser_scenarios(run.full_log_text);
                if (has_verdict && scenarios->no_browser_skip && parse.count("pass") == 0 && parse.count("fail") == 0 &&
                    parse.count("cancelled") == 0)
                {
                    has_verdict = false;
                    run.status = "failed";
                    run.reason = "browser-missing";
                }
            }
            std::string verdict = has_verdict ? web_test_verdict(parse, run) : std::string();
            // A partial run that ran no named test (a pattern nothing matched, a file with no tests) is
            // never green, whatever node's file-level totals say.
            bool partial_matched_nothing = false;
            if (verdict == "green" && ctx.web_scope.partial() && web_test_named_pass_count(run.full_log_text) == 0)
            {
                verdict = "red";
                partial_matched_nothing = true;
            }

            nlohmann::json summary{{"tail", nlohmann::json(run.tail)}, {"nodeVersion", node.version}};
            if (partial_matched_nothing)
            {
                summary["partialMatchedNothing"] = true;
            }
            if (!run.reason.empty())
            {
                summary["reason"] = run.reason;
            }
            summary.update(browser_fields);
            // The run's tree commit record, and the limit hit.
            summary["memory"] = run.memory;
            if (run.memory_limit_hit.is_object())
            {
                summary["memoryLimit"] = run.memory_limit_hit;
            }
            if (scenarios.has_value())
            {
                summary.update(detail::browser_scenarios_summary(*scenarios));
                // The runner's survivor count as its own field (null when the line is absent); no verdict reads it.
                const std::optional<int> survivors = detail::parse_teardown_survivors(run.full_log_text);
                summary["teardownSurvivors"] = survivors.has_value() ? nlohmann::json(*survivors) : nlohmann::json(nullptr);
            }
            if (!parse.line.empty())
            {
                nlohmann::json totals_lines = nlohmann::json::array();
                for (const std::string_view key : {"tests", "suites", "pass", "fail", "cancelled", "skipped", "todo", "duration_ms"})
                {
                    if (const auto it = parse.line.find(std::string(key)); it != parse.line.end())
                    {
                        totals_lines.push_back(it->second);
                    }
                }
                summary["totalsLines"] = std::move(totals_lines);
            }
            if (parse.conclusive())
            {
                nlohmann::json totals{{"tests", parse.count("tests")}, {"pass", parse.count("pass")}, {"fail", parse.count("fail")},
                    {"cancelled", parse.count("cancelled")}, {"skipped", parse.count("skipped")}, {"todo", parse.count("todo")}};
                if (parse.value.contains("suites"))
                {
                    totals["suites"] = parse.count("suites");
                }
                if (parse.value.contains("duration_ms"))
                {
                    totals["durationMs"] = std::strtod(parse.value.at("duration_ms").c_str(), nullptr);
                }
                summary["webSummary"] = std::move(totals);
            }
            if (!parse.failing_tests.empty() || !parse.excerpt.empty())
            {
                summary["failingTests"] = parse.failing_tests;
                summary["failureExcerpt"] = parse.excerpt;
            }

            // Verdict first, then the row: a waiter that sees the terminal
            // status finds the verdict already there.
            if (has_verdict)
            {
                (void)write_queue->submit([&](Storage::Database& db) { return Storage::set_build_job_verdict(db, ctx.job_id, verdict); }).get();
            }
            // The web attestation (or why there is none) is
            // decided BEFORE the row turns terminal, so a waiter that sees the
            // job finished finds the row -- and the reason -- already there.
            summary["attestation"] = record_web_test_attestation(write_queue, ctx, run, has_verdict ? verdict : std::string(), parse);
            (void)write_queue->submit([&](Storage::Database& db) {
                return Storage::finish_build_job(db, ctx.job_id, run.status, run.exit_code, row_summary_dump(summary));
            }).get();
            release_slot();
            finish_build_job_bookkeeping(write_queue, ctx, run.status, run.exit_code, run.log_path, has_verdict ? verdict : "none", run.cancel_reason);
        }

        // The gate's `web` phase (see gate_runs_web_phase): the
        // FIRST step on the job's row (it turns the row 'running' and opens
        // the log), attached to the job-wide registry entry so a cancel or
        // the profile's timeoutSec reaches it. Never finishes the row.
        GateWebPhase run_gate_web_phase(Storage::WriteQueue* write_queue, const BuildJobSpawnContext& ctx,
            const std::shared_ptr<Orchestrator::BuildJobRegistry::Entry>& entry)
        {
            GateWebPhase out;
            const kaarne::Build::BuildProfileWebTest& web = *ctx.web_test;
            out.record.started_at = Orchestrator::utc_now_iso_millis();
            const auto started = std::chrono::steady_clock::now();
            const auto close_record = [&]() {
                out.record.finished_at = Orchestrator::utc_now_iso_millis();
                out.record.duration_sec = std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
            };

            // No Node, or one below the floor, is a failed web
            // phase -- the row still goes 'running' with a log naming why.
            const NodeProbe node = probe_node_version(ctx.working_dir, ctx.web_test_env);
            if (!node.found || node.major < web.minNodeMajor)
            {
                out.reason = node.found ? "node-too-old" : "node-missing";
                out.why = node.found ? "Node " + node.version + " is older than the profile's minNodeMajor " + std::to_string(web.minNodeMajor)
                                     : "Node.js is not available on PATH (" + node.detail + ")";
                if (!node.version.empty())
                {
                    out.summary_fields["nodeVersion"] = node.version;
                }
                const std::string line = "Kaarne: GATE-WEB phase \"web\" FAILED (" + out.reason + "): " + out.why;
                std::error_code dir_ec;
                const std::filesystem::path log_dir = build_job_log_dir(ctx.working_dir);
                std::filesystem::create_directories(log_dir, dir_ec);
                const std::filesystem::path log_path = log_dir / (ctx.job_id + ".log");
                {
                    std::ofstream log(log_path, std::ios::trunc | std::ios::binary);
                    log << line << "\n";
                }
                out.log_path = kaarne::utf8_string(log_path);
                const auto row_started = write_queue->submit([&](Storage::Database& db) {
                    return Storage::start_build_job_running(db, ctx.job_id, std::nullopt, std::string{}, out.log_path);
                }).get();
                out.run.tail = {line};
                close_record();
                if (row_started.has_value() && !*row_started)
                {
                    // A canceller closed the queued row meanwhile
                    // -- this phase is cancelled, not failed (the row stays closed).
                    out.reason = "cancelled";
                    out.why = "cancelled";
                    if (entry)
                    {
                        out.run.cancel_reason = entry->cancel_reason;
                    }
                    out.cancelled = true;
                    out.record.status = "cancelled";
                    out.record.reason = out.reason;
                    return out;
                }
                std::cerr << "Kaarne: build job " << ctx.job_id << " (" << ctx.action << ") web phase failed: " << out.why << std::endl;
                out.record.status = "failed";
                out.record.reason = out.reason;
                return out;
            }

            // A machine-wide web slot for the
            // node run (the row stays 'queued' while it waits; released when
            // this function returns). Abandoned = cancelled/shutdown while
            // waiting: nothing ran, the row is closed by the caller like a
            // cancelled web run, after a one-line log so it has one.
            Orchestrator::GateSlotHold web_slot;
            publish_gate_phase(ctx.job_id, "web-queued", "checking the machine-wide web-test slots", {});
            if (wait_for_web_slot(write_queue, ctx, web_slot, "queued", entry) != GateWaitOutcome::Acquired)
            {
                out.reason = "cancelled";
                out.why = "cancelled while waiting for a web-test slot";
                const std::string line = "Kaarne: GATE-WEB phase \"web\" cancelled while waiting for a machine-wide web-test slot";
                std::error_code dir_ec;
                const std::filesystem::path log_dir = build_job_log_dir(ctx.working_dir);
                std::filesystem::create_directories(log_dir, dir_ec);
                const std::filesystem::path log_path = log_dir / (ctx.job_id + ".log");
                {
                    std::ofstream log(log_path, std::ios::trunc | std::ios::binary);
                    log << line << "\n";
                }
                out.log_path = kaarne::utf8_string(log_path);
                // Turns the row 'running' only while it is still
                // queued (an in-process cancel left it so: the caller closes it);
                // a row another process's cancel already closed stays closed --
                // the refusal needs no other handling, this phase is cancelled
                // either way.
                (void)write_queue->submit([&](Storage::Database& db) {
                    return Storage::start_build_job_running(db, ctx.job_id, std::nullopt, std::string{}, out.log_path);
                }).get();
                out.run.tail = {line};
                if (entry)
                {
                    out.run.cancel_reason = entry->cancel_reason;
                }
                close_record();
                out.cancelled = true;
                out.record.status = "cancelled";
                out.record.reason = out.reason;
                return out;
            }
            publish_gate_phase(ctx.job_id, "web", "", {});

            JobStepOptions options;
            options.job_entry = entry;
            options.first_step = true;
            options.finish_row = false;
            options.append_log = false;
            options.bare_env = true;
            options.bare_env_removals = web_test_env_removals();
            options.timeout_sec = web.timeoutSec;
            options.extra_env = ctx.web_test_env;
            options.storage = storage_for_step(ctx); // The log's first line (the env stays bare)
            options.banner = "Kaarne: GATE-WEB phase \"web\" (before the suite; no gate lock; machine-wide web-test slot " +
                kaarne::utf8_string(web_slot.path().filename()) + ") on node " + node.version + " (floor v" +
                std::to_string(web.minNodeMajor) + "), timeout " + std::to_string(web.timeoutSec) + " s: " + web.command;
            const auto on_started = [&ctx](const std::string& log_path) {
                notify_build_job_owner(ctx.notify, ctx.job_id,
                    build_job_notification_prefix(ctx.job_id) + "started exit=- log=" + log_path + " | action=" + ctx.action + " phase=web (GATE-WEB)");
            };
            // action "webtest": bare environment, and no test-child linger
            // watch (that one looks for the doctest binary).
            Platform::CommandSpec web_spec = web_test_command_spec(web.command);
            web_spec.memory_limit = web_step_memory_limit(web, /*browser=*/false);
            out.run = run_job_to_completion(write_queue, ctx.job_id, ctx.working_dir, std::move(web_spec), "webtest", on_started,
                /*gate_hold=*/nullptr, /*check_canary=*/false, &options);
            web_slot.release();
            close_record();
            out.log_path = out.run.log_path;
            out.record.exit_code = out.run.exit_code;
            record_step_memory(out.record, out.run);

            const WebTestParse parse = parse_web_test_output(out.run.full_log_text);
            out.cancelled = out.run.status == "cancelled";
            // A timeout / crash / cancel says nothing about the suite.
            const bool has_verdict = out.run.reason.empty() && !out.cancelled;
            const std::string verdict = has_verdict ? web_test_verdict(parse, out.run) : std::string();
            out.green = verdict == "green";

            out.summary_fields["nodeVersion"] = node.version;
            if (parse.conclusive())
            {
                out.record.summary = GateSummary{
                    .matched = true, .total = parse.count("tests"), .passed = parse.count("pass"), .failed = parse.count("fail"), .skipped = parse.count("skipped")};
                out.record.web_summary = nlohmann::json{{"tests", parse.count("tests")}, {"pass", parse.count("pass")}, {"fail", parse.count("fail")},
                    {"cancelled", parse.count("cancelled")}, {"skipped", parse.count("skipped")}, {"todo", parse.count("todo")}};
                out.summary_fields["webSummary"] = out.record.web_summary;
            }
            if (!parse.line.empty())
            {
                nlohmann::json totals_lines = nlohmann::json::array();
                for (const std::string_view key : {"tests", "suites", "pass", "fail", "cancelled", "skipped", "todo", "duration_ms"})
                {
                    if (const auto it = parse.line.find(std::string(key)); it != parse.line.end())
                    {
                        totals_lines.push_back(it->second);
                    }
                }
                out.summary_fields["webTotalsLines"] = std::move(totals_lines);
            }
            if (!out.green && (!parse.failing_tests.empty() || !parse.excerpt.empty()))
            {
                out.summary_fields["webFailingTests"] = parse.failing_tests;
                out.summary_fields["webFailureExcerpt"] = parse.excerpt;
            }

            if (out.green)
            {
                out.record.status = "succeeded";
                return out;
            }
            out.record.status = out.cancelled ? "cancelled" : "failed";
            if (!out.run.reason.empty())
            {
                out.reason = out.run.reason;
                out.why = out.cancelled ? "cancelled" : "the web phase ended with reason=" + out.run.reason;
            }
            else if (out.cancelled)
            {
                out.reason = "cancelled";
                out.why = "cancelled";
            }
            else if (verdict == "red")
            {
                out.reason = "web-red";
                out.why = "web tests red: " + std::to_string(parse.count("fail")) + " failed, " + std::to_string(parse.count("cancelled")) +
                    " cancelled of " + std::to_string(parse.count("tests")) + ", exit " + std::to_string(out.run.exit_code);
                if (!parse.failing_tests.empty())
                {
                    out.why += "; failing: " + parse.failing_tests.front() +
                        (parse.failing_tests.size() > 1 ? " and " + std::to_string(parse.failing_tests.size() - 1) + " more" : std::string());
                }
            }
            else
            {
                out.reason = "web-inconclusive";
                out.why = "the web run printed no totals (exit " + std::to_string(out.run.exit_code) + ")";
            }
            out.record.reason = out.why;
            return out;
        }

        // Runs entirely off the dispatching thread — see this file's own
        // top-of-file comment for why this is its own std::jthread
        // (BuildJobRegistry-tracked, not detached) rather
        // than deps.spawn_background_job, and the (now-fixed) v1 gap
        // in capturing a raw WriteQueue*. NEVER touches dispatch_mutex_ —
        // there is none to touch from here — every row write goes through
        // write_queue->submit(...).get().
        void run_build_job_in_background_body(Storage::WriteQueue* write_queue, BuildJobSpawnContext ctx);

        // A job thread never ends silently: an exception
        // that escapes the job (std::jthread has no handler; std::terminate
        // otherwise) is caught here AFTER every RAII hold of the job unwound
        // (gate lock, concurrent/web slot, ticket, registry entry, phase
        // state); the row is finished failed with summary.reason
        // "job-thread-exception" if it is still open, and the scheduler slot
        // is given back unless the job already released it.
        void fail_row_after_job_thread_exception(Storage::WriteQueue* write_queue, const std::string& job_id, const std::string& what) noexcept
        {
            try
            {
                const std::string detail = sanitize_utf8_lossy(cap_log_line(what, 512));
                const nlohmann::json summary{{"reason", "job-thread-exception"}, {"detail", detail}};
                const auto closed = write_queue
                                        ->submit([&](Storage::Database& db) -> std::expected<bool, Error> {
                                            auto row = Storage::get_build_job(db, job_id);
                                            if (!row || !row->has_value() || ((*row)->status != "queued" && (*row)->status != "running"))
                                            {
                                                return false;
                                            }
                                            auto finished = Storage::finish_build_job(db, job_id, "failed", std::nullopt, row_summary_dump(summary));
                                            if (!finished)
                                            {
                                                return std::unexpected(finished.error());
                                            }
                                            return true;
                                        })
                                        .get();
                const std::string line = "build job " + job_id + " job thread ended by an exception (" + detail + ")" +
                    (closed.has_value() && *closed ? std::string(" -- row finished failed, reason job-thread-exception") : std::string(" -- row already closed"));
                std::cerr << "Kaarne: " << line << std::endl;
                kaarne::append_server_log_line(line);
            }
            catch (...)
            {
                std::cerr << "Kaarne: build job " << job_id << " job thread exception handler failed too" << std::endl;
            }
        }

        void run_build_job_in_background(Storage::WriteQueue* write_queue, BuildJobSpawnContext ctx)
        {
            const std::string job_id = ctx.job_id;
            const Orchestrator::BuildJobClass job_class = ctx.job_class;
            const std::string scheduler_key = ctx.scheduler_key;
            t_in_job_thread = true;
            t_job_slot_released = false;
            try
            {
                run_build_job_in_background_body(write_queue, std::move(ctx));
            }
            catch (const std::exception& e)
            {
                fail_row_after_job_thread_exception(write_queue, job_id, e.what());
                release_job_slot(job_class, scheduler_key);
            }
            catch (...)
            {
                fail_row_after_job_thread_exception(write_queue, job_id, "non-std exception");
                release_job_slot(job_class, scheduler_key);
            }
            t_in_job_thread = false;
        }

        void run_build_job_in_background_body(Storage::WriteQueue* write_queue, BuildJobSpawnContext ctx)
        {
            // `webtest` bypasses every gate step below.
            if (ctx.action == "webtest")
            {
                run_web_test_job(write_queue, std::move(ctx));
                return;
            }
            // A top-level
            // `test` job whose gate block configures phases runs the phased
            // gate instead (see run_phased_test_job). `all` and every profile
            // without phases take the unchanged whole-suite path below.
            // `test scope=quick|touched` (see
            // run_scoped_test_job): never the gate path below.
            if (ctx.attempt_of.empty() && ctx.action == "test" && ctx.test_scope == TestScope::Kind::Cases)
            {
                run_cases_test_job(write_queue, std::move(ctx)); // its own function, never a branch of the scoped job
                return;
            }
            if (ctx.attempt_of.empty() && ctx.action == "test" && ctx.test_scope != TestScope::Kind::Full)
            {
                run_scoped_test_job(write_queue, std::move(ctx));
                return;
            }
            if (ctx.attempt_of.empty() && ctx.action == "test" && ctx.gate.has_value() && ctx.gate->phased() && !ctx.gate_lock_dir.empty() &&
                !ctx.direct_command.has_value())
            {
                run_phased_test_job(write_queue, std::move(ctx));
                return;
            }
            // GATE-WEB-PHASE -- an unphased top-level `test` and
            // every top-level `all` run the profile's web suite FIRST, before
            // the gate ticket, the etiquette wait and the gate lock.
            // That web step holds a machine-wide web-test slot
            // (run_gate_web_phase) for the node run only. From then
            // on the row is 'running' and one job-wide registry entry spans
            // the web step and the suite step (cancel reaches either, and the
            // waits in between); the row is finished once, with phases=[web].
            // A profile without `webTest` skips this block: `web` stays empty
            // and every line below runs exactly as before.
            std::shared_ptr<Orchestrator::BuildJobRegistry::Entry> web_entry;
            struct WebEntryGuard
            {
                const std::string& job_id;
                const std::shared_ptr<Orchestrator::BuildJobRegistry::Entry>& entry;
                ~WebEntryGuard()
                {
                    if (entry)
                    {
                        Orchestrator::BuildJobRegistry::instance().unregister_job(job_id, entry);
                    }
                }
            } web_entry_guard{ctx.job_id, web_entry};
            std::optional<GateWebPhase> web;
            if (gate_runs_web_phase(ctx))
            {
                web_entry = Orchestrator::BuildJobRegistry::instance().register_multi_step_job(ctx.job_id);
                publish_gate_phase(ctx.job_id, "web", "", {});
                web = run_gate_web_phase(write_queue, ctx, web_entry);
                Orchestrator::BuildJobRegistry::instance().clear_job_phase(ctx.job_id);
                if (!web->green)
                {
                    const std::string why = web->cancelled ? std::string("cancelled") : "the web phase is not green (" + web->why + ")";
                    finish_gate_job_without_suite(write_queue, ctx, *web, {web->record}, web->cancelled ? "cancelled" : "failed", web->reason,
                        "Kaarne: GATE-WEB the " + ctx.action + " step SKIPPED -- " + why + " (the gate lock never taken, no attestation)",
                        web->cancelled ? "inconclusive" : "red", web->run.cancel_reason);
                    return;
                }
            }
            // A web-phase job whose wait below ends without running the suite
            // closes its own (already running) row.
            const auto finish_web_job_unrun = [&](const std::string& status, const std::string& reason, const std::string& line) {
                finish_gate_job_without_suite(write_queue, ctx, *web, {web->record}, status, reason, line, "", web_entry->cancel_reason);
            };
            const std::string_view expected_row_status = web ? "running" : "queued";
            // A job that
            // will take the machine-wide gate registers its ticket the moment
            // it holds its scheduler slot, BEFORE the etiquette wait below
            // (whose "kaarne_tests.exe already running" block is the gate-busy
            // case under another name -- an unticketed 30 s race otherwise).
            // Key = the row's own queued_at, so a restart-survivor keeps its
            // place and a fast re-submitter (a NEWER row) never overtakes it.
            // Declared first: it must outlive both waits; the gate wait drops
            // it the moment the lock is ours, and every other exit path drops
            // it here.
            std::unique_ptr<Orchestrator::GateTicketHold> gate_ticket;
            if (build_job_takes_gate_lock(ctx.action, ctx.attempt_of) && !ctx.gate_lock_dir.empty())
            {
                std::string queued_at;
                if (auto row = write_queue->submit([&](Storage::Database& db) { return Storage::get_build_job(db, ctx.job_id); }).get();
                    row.has_value() && row->has_value())
                {
                    queued_at = (*row)->queued_at;
                }
                std::string key = Orchestrator::gate_ticket_key_from_utc(queued_at);
                if (key.empty())
                {
                    queued_at = Orchestrator::utc_now_iso_millis();
                    key = Orchestrator::gate_ticket_key_from_utc(queued_at);
                }
                gate_ticket = std::make_unique<Orchestrator::GateTicketHold>(Orchestrator::gate_ticket_dir(ctx.gate_lock_dir), key,
                    Orchestrator::format_daemon_gate_ticket_owner(ctx.job_id, ctx.session_id, ctx.action, queued_at));
                ctx.gate_ticket = gate_ticket.get();
            }

            // BEFORE the gate lock below (a rerun child, ctx.attempt_of
            // non-empty, never reaches this function at all -- it runs
            // through run_gate_rerun_job instead, so this only ever gates a
            // top-level job). A `configure` job never needs either
            // ninja.exe or kaarne_tests.exe, so build_job_needs_etiquette_
            // check skips it entirely -- see that function's own comment.
            if (build_job_needs_etiquette_check(ctx.action))
            {
                if (wait_for_build_etiquette(write_queue, ctx, {}, expected_row_status, web_entry) != GateWaitOutcome::Acquired)
                {
                    // Cancelled, or shutting down -- same handling as
                    // wait_for_gate_lock's own non-Acquired branch below:
                    // nothing was spawned, the row is left exactly as the
                    // canceller/shutdown left it, just give the scheduler
                    // slot back. After a web phase the row is
                    // this job's to close.
                    if (web)
                    {
                        ctx.gate_ticket = nullptr;
                        gate_ticket.reset();
                        finish_web_job_unrun("cancelled", web_entry->cancel_reason,
                            "Kaarne: GATE-WEB the " + ctx.action + " step SKIPPED -- cancelled while waiting for the build etiquette");
                        return;
                    }
                    release_job_slot(ctx.job_class, ctx.scheduler_key);
                    return;
                }
            }

            // A top-
            // level test|all job runs the suite only while it owns the
            // machine-wide gate lock; the SAME dir a manual GATE PROTOCOL
            // runner mkdirs. Declared first so it outlives every spawn below
            // (primary AND gate rerun children) and is released on any exit
            // path; released explicitly BEFORE release_slot further down.
            GateLockHold gate_hold;
            if (build_job_takes_gate_lock(ctx.action, ctx.attempt_of) && !ctx.gate_lock_dir.empty())
            {
                const GateWaitOutcome outcome = web ? wait_for_gate_lock(write_queue, ctx, gate_hold, expected_row_status, web_entry)
                                                    : wait_for_gate_lock(write_queue, ctx, gate_hold);
                if (web && outcome != GateWaitOutcome::Acquired)
                {
                    // The row is running (its web phase ran) --
                    // close it here; the suite never ran.
                    ctx.gate_ticket = nullptr;
                    gate_ticket.reset();
                    if (outcome == GateWaitOutcome::Unavailable)
                    {
                        finish_web_job_unrun("failed", "gate-lock-unavailable",
                            "Kaarne: GATE-WEB the " + ctx.action + " step SKIPPED -- gate lock dir \"" + kaarne::utf8_string(ctx.gate_lock_dir) +
                                "\" could not be created");
                    }
                    else
                    {
                        finish_web_job_unrun("cancelled", web_entry->cancel_reason,
                            "Kaarne: GATE-WEB the " + ctx.action + " step SKIPPED -- cancelled while waiting for the gate lock");
                    }
                    return;
                }
                if (outcome == GateWaitOutcome::Unavailable)
                {
                    const std::string why = "gate lock dir \"" + kaarne::utf8_string(ctx.gate_lock_dir) +
                        "\" could not be created (KAARNE_GATE_LOCK_DIR / config.json gate_lock_dir / <build root>/.gate-lock) -- "
                        "the job never ran";
                    std::cerr << "Kaarne: build job " << ctx.job_id << " failed: " << why << std::endl;
                    const nlohmann::json summary{{"tail", nlohmann::json::array({why})}};
                    (void)write_queue->submit([&](Storage::Database& db) { return Storage::finish_build_job(db, ctx.job_id, "failed", std::nullopt, row_summary_dump(summary)); })
                        .get();
                    release_job_slot(ctx.job_class, ctx.scheduler_key);
                    notify_build_job_owner(
                        ctx.notify, ctx.job_id,
                        build_job_notification_prefix(ctx.job_id) + "finished exit=- log= | action=" + ctx.action + " status=failed verdict=pending (" +
                            why + ")");
                    return;
                }
                if (outcome != GateWaitOutcome::Acquired)
                {
                    // Cancelled (row already closed out by the canceller) or
                    // shutting down (row stays 'queued' for the next start's
                    // reconcile). Nothing was spawned; give the slot back.
                    release_job_slot(ctx.job_class, ctx.scheduler_key);
                    return;
                }
                ctx.gate_hold = &gate_hold;
                ctx.gate_ticket = nullptr; // already dropped by wait_for_gate_lock on acquisition
                gate_ticket.reset();
            }

            // The child is a Platform::CommandSpec --
            // `all` is the configure && build [targets] && test chain,
            // every other action one launcher
            // invocation; see build_job_launcher_command's own comment.
            const Platform::CommandSpec command = ctx.direct_command.has_value()
                ? Platform::CommandSpec::from_command_line(*ctx.direct_command)
                : build_job_launcher_command(ctx.launcher_path, ctx.action, ctx.targets, ctx.desktop_step);
            // "build job <id> started ..." to the
            // owning session, the moment the row is durably 'running'.
            // `exit=-` keeps the one-line shape the task specifies
            // ("build job <id> <started|finished> exit=<code> log=<path>")
            // for a job that has no exit code yet.
            const bool top_level = ctx.attempt_of.empty();
            std::function<void(const std::string&)> on_started;
            if (top_level)
            {
                on_started = [&ctx](const std::string& log_path) {
                    notify_build_job_owner(
                        ctx.notify, ctx.job_id,
                        build_job_notification_prefix(ctx.job_id) + "started exit=- log=" + log_path + " | action=" + ctx.action);
                };
            }
            // `top_level` (this job's own attempt_of empty) is exactly
            // "check_canary": a gate rerun child calls run_job_to_completion
            // through run_gate_rerun_job instead, which never passes true.
            RunToCompletionResult primary;
            if (!web)
            {
                JobStepOptions step;
                step.storage = storage_for_step(ctx);
                if (!ctx.build_config.empty())
                {
                    step.extra_env.emplace_back(std::string(kBuildConfigEnv), ctx.build_config);
                }
                primary = run_job_to_completion(
                    write_queue, ctx.job_id, ctx.working_dir, command, ctx.action, on_started, ctx.gate_hold, /*check_canary=*/top_level, &step);
            }
            else
            {
                // The suite is the job's second step -- appended to
                // the web phase's log, attached to the job-wide entry (the row
                // already 'running', "started" already sent) -- and the row is
                // finished here, once, with the same tail/reason/doctestLines
                // run_job_to_completion would have written plus phases=[web]
                // and the web fields. `primary` holds the suite's text only.
                JobStepOptions step;
                step.job_entry = web_entry;
                step.first_step = false;
                step.append_log = true;
                step.finish_row = false;
                step.storage = storage_for_step(ctx);
                primary = run_job_to_completion(write_queue, ctx.job_id, ctx.working_dir, command, ctx.action, /*on_started=*/{}, ctx.gate_hold,
                    /*check_canary=*/top_level, &step);
                nlohmann::json summary{{"tail", primary.tail}, {"phases", gate_phase_records_json({web->record})}};
                if (!primary.reason.empty())
                {
                    summary["reason"] = primary.reason;
                }
                {
                    // The job's peaks over the web phase and the suite.
                    GatePhaseRecord suite_step{.name = ctx.action};
                    record_step_memory(suite_step, primary);
                    add_memory_summary(summary, {web->record, suite_step});
                }
                if (primary.summary_structured)
                {
                    summary["doctestLines"] = primary.doctest_lines;
                }
                for (const auto& [key, value] : web->summary_fields.items())
                {
                    summary[key] = value;
                }
                if (step.storage != nullptr && BuildStorage::records_provenance(*step.storage))
                {
                    summary["storage"] = BuildStorage::summary_json(*step.storage, primary.full_log_text, /*test_phase_ran=*/true); // the suite after the web phase
                    BuildStorage::add_pg_clusters_summary(summary, primary.full_log_text);
                }
                if (primary.log_path.empty())
                {
                    primary.log_path = web->log_path;
                }
                (void)write_queue
                    ->submit([&](Storage::Database& db) {
                        return Storage::finish_build_job(db, ctx.job_id, primary.status, primary.exit_code, row_summary_dump(summary));
                    })
                    .get();
            }

            // verdict computation. Only
            // ever runs for a TOP-LEVEL `test` job (ctx.attempt_of empty —
            // a rerun child's own ctx never carries `gate` at all, so this
            // is doubly guarded) with a gate policy actually configured;
            // every other job (configure/build/all, or a `test` job whose
            // resolved profile has no `gate` block) leaves `verdict` NULL,
            // byte-identical to before this task.
            std::string verdict_for_note = "pending";
            if (ctx.attempt_of.empty() && ctx.action == "test" && ctx.gate.has_value())
            {
                verdict_for_note = evaluate_gate_verdict(write_queue, ctx, primary);
            }

            // After the verdict (the row is already
            // terminal), before the slot is released or the owner is told
            // "finished": a caller that reacts to the finished line by
            // merging must find the attestation already there.
            (void)record_build_job_attestation(write_queue, ctx, primary);

            // The suite (and every rerun) is over: give the
            // machine-wide gate back BEFORE the scheduler slot, so whichever
            // runner is next (a manual one retrying mkdir, or the job the
            // release_slot below hands this slot to) can take it at once.
            ctx.gate_hold = nullptr;
            gate_hold.release();

            // This job's own slot is free the instant its row (and, for a
            // `test` job with a gate, its whole rerun chain) is terminal;
            // hand it to whatever's next in the (class, key) FIFO (or just
            // release it) BEFORE the log-pruning/origin-note bookkeeping
            // below, so a queued sibling starts as soon as possible rather
            // than waiting on this job's own tail-end housekeeping. NEVER
            // touches dispatch_mutex_ -- this whole function already runs
            // off the dispatching thread (this file's own top-of-file
            // comment).
            release_job_slot(ctx.job_class, ctx.scheduler_key);

            // Same place as
            // finish_build_job_bookkeeping's: verdict + attestation written,
            // gate lock and slot released, before the "finished" line.
            const bool test_history_job = ctx.action == "test" || ctx.action == "all";
            if (test_history_job)
            {
                (void)kaarne::Build::ingest_build_job_test_cases(*write_queue, ctx.job_id, test_history_scope(ctx));
            }

            // "build job <id> finished ..." to the
            // owning session. AFTER release_slot (a queued sibling's own
            // start — and its own "started" line to ITS owner — is never
            // delayed by this delivery), and after the gate verdict chain,
            // so `verdict=` is the real one. The row went terminal earlier
            // (run_job_to_completion's finish_build_job) — the ordering
            // notify_build_job_owner's own contract requires.
            // Not for a cancel that came from the owning
            // session's own lifecycle (stop/delete/reap): that session is
            // the one being torn down, there is nobody to tell.
            if (top_level && primary.cancel_reason.empty())
            {
                notify_build_job_owner(
                    ctx.notify, ctx.job_id,
                    build_job_notification_prefix(ctx.job_id) + "finished exit=" + std::to_string(primary.exit_code) +
                        " log=" + primary.log_path + " | action=" + ctx.action + " status=" + primary.status +
                        " verdict=" + verdict_for_note);
            }

            prune_old_build_logs(build_job_log_dir(ctx.working_dir));

            // ON FINISH: if origin is a task, one `work update` note —
            // `verdict=pending` when no gate applied (honest about "a
            // verdict might be computed later" for a
            // profile that never gets a gate block); the REAL computed
            // verdict otherwise.
            if (ctx.origin_kind == "task" && !ctx.origin_id.empty())
            {
                const std::string note = "[build " + ctx.job_id + "] " + ctx.action + " · " +
                    (primary.status == "succeeded" ? "succeeded" : "failed") + " (exit " + std::to_string(primary.exit_code) +
                    ") · verdict=" + verdict_for_note + " · " + primary.log_path;
                auto noted = write_queue
                                 ->submit([&](Storage::Database& db) {
                                     return Storage::update_task(
                                         db, ctx.origin_id, Storage::TaskUpdate{.note = note, .note_is_attestation = true});
                                 })
                                 .get();
                if (!noted)
                {
                    std::cerr << "Kaarne: build job " << ctx.job_id
                              << " finished but its origin task note failed (task deleted/reassigned meanwhile?): " << noted.error().message
                              << std::endl;
                }
            }
            if (test_history_job)
            {
                (void)kaarne::Build::maybe_purge_test_case_history(*write_queue);
            }
        }

        // ------------------------------------------------------------------
        // Caller-context resolution + the bounded status
        // long-poll shared by every job-spawning action and
        // action="status".
        // ------------------------------------------------------------------

        struct BuildCallerContext
        {
            std::string session_id; // "" = the bare operator
            std::string working_dir;
            std::optional<std::int64_t> repo_id;
            std::string origin_kind;
            std::string origin_id;
            // The calling
            // session's OWN resolved roster profile's
            // can_build_primary_checkout flag — false (unchanged/refused)
            // for the bare operator, which has no owning session and
            // therefore no profile to resolve at all.
            bool can_build_primary_checkout = false;
        };

        [[nodiscard]] std::expected<BuildCallerContext, Error> resolve_build_caller_context(
            ToolDeps& deps, const nlohmann::json& arguments, std::string_view action_name)
        {
            BuildCallerContext ctx;

            if (deps.own_agent_session_id)
            {
                // An agent gets NO workingDir
                // argument — `arguments` is never even inspected for one
                // on this path, so a session-owning caller has no way to
                // point this tool at a directory other than its own
                // recorded working_dir.
                ctx.session_id = *deps.own_agent_session_id;
                auto row = Storage::get_agent_session(deps.db, ctx.session_id);
                if (!row)
                {
                    return std::unexpected(make_internal_error(row.error().message));
                }
                if (!row->has_value())
                {
                    return std::unexpected(make_internal_error(
                        "build action=\"" + std::string(action_name) + "\": no agent_session row for the calling session \"" + ctx.session_id +
                        "\" — should be unreachable"));
                }
                ctx.working_dir = (*row)->working_dir;
                ctx.repo_id = (*row)->repo_id;
                if (ctx.working_dir.empty())
                {
                    return std::unexpected(make_invalid_params(
                        "build action=\"" + std::string(action_name) +
                        "\": the calling session has no recorded working_dir — cannot resolve a checkout to build"));
                }

                // resolve the calling session's own roster profile by
                // ROLE NAME, same lookup ToolsOrchestrator.cpp's own
                // can_delegate/max_delegation_depth resolution already
                // does — an ad-hoc/no-role launch (empty role, or a role
                // name with no matching roster row) simply leaves
                // can_build_primary_checkout at its false default.
                // The lesser policy bit from
                // the session's own immutable binding, never a live lookup.
                {
                    auto authority = session_authority(deps.db, **row);
                    if (!authority)
                    {
                        return std::unexpected(make_internal_error(authority.error().message));
                    }
                    ctx.can_build_primary_checkout = authority->has_data(Storage::kPolicyCapBuildPrimaryCheckout);
                }

                // origin_kind/origin_id: the session's own 'spawned'
                // work_link (AgentSessionOrigin's own header comment,
                // AgentSessionStore.hpp) — a point-in-time copy, not a
                // live join (this row's own header comment on why).
                auto backlinks = Storage::list_backlinks(deps.db, "session", ctx.session_id);
                if (!backlinks)
                {
                    return std::unexpected(make_internal_error(backlinks.error().message));
                }
                for (const auto& link : *backlinks)
                {
                    if (link.relation == "spawned")
                    {
                        ctx.origin_kind = link.owner_kind;
                        ctx.origin_id = link.owner_id;
                        break;
                    }
                }
            }
            else
            {
                // The bare operator (stdio, no owning session) — the ONE
                // caller shape that may supply `workingDir` at all.
                auto working_dir = optional_field<std::string>(arguments, "workingDir", std::string{});
                if (!working_dir)
                {
                    return std::unexpected(std::move(working_dir).error());
                }
                if (working_dir->empty())
                {
                    return std::unexpected(make_invalid_params(
                        "build action=\"" + std::string(action_name) +
                        "\": the bare operator (no owning session) must pass `workingDir` explicitly"));
                }
                ctx.working_dir = *working_dir;
            }

            // Refuse the primary checkout for EVERY caller
            // (agent or operator) — no profile-NAME carve-out — UNLESS the
            // caller's OWN resolved roster profile has
            // can_build_primary_checkout=true
            // (resolved just above; always false
            // for the bare operator). "Primary checkout" is exactly what
            // Server.cpp's own self-heal step and
            // write_build_presets_for_checkout use: KAARNE_PROJECT_ROOT for a
            // main checkout. In a nested Codex/Claude MCP process launched
            // inside a linked worktree, that variable names the worktree for
            // tool discovery. Its .git/commondir metadata names the actual
            // main checkout; use that for the guard instead. If metadata is
            // absent or invalid, retain the conservative original refusal.
            if (auto primary_root = kaarne::brand_env("PROJECT_ROOT");
                primary_root && !primary_root->empty() && !ctx.can_build_primary_checkout)
            {
                // A nested MCP server in a linked worktree receives that worktree as
                // KAARNE_PROJECT_ROOT; map it to the main checkout (on disk, no git
                // process) and keep the original on any doubt.
                const auto linked_main = Orchestrator::linked_worktree_main_checkout(kaarne::path_from_utf8(*primary_root));
                const std::string effective_primary = linked_main ? kaarne::utf8_string(*linked_main) : *primary_root;
                const std::string normalized_primary = Storage::normalize_path(effective_primary);
                const std::string normalized_working = Storage::normalize_path(ctx.working_dir);
                if (path_equal_or_under(normalized_working, normalized_primary))
                {
                    return std::unexpected(make_forbidden(
                        "build action=\"" + std::string(action_name) + "\": refused — \"" + ctx.working_dir +
                        "\" is (or is under) the primary checkout \"" + effective_primary +
                        "\" (KAARNE_PROJECT_ROOT=\"" + *primary_root +
                        "\") — the build tool never builds the one checkout an operator's IDE actually opens, for every "
                        "caller, agent or operator, unless the calling session's own roster profile has "
                        "can_build_primary_checkout=true; build from an isolated worktree instead"));
                }
            }

            return ctx;
        }

        // The COMPACT default
        // response of every per-job build return. The log TAIL used to ride
        // on every wait/status/run return (structured `lastLines` +
        // `summary.tail` + a text block, ~9 KB a call, a large share of all tool-
        // result bytes) although nobody reads it when
        // the job is green. Now a terminal job answers with the EVIDENCE a
        // Verifier quotes -- the `[doctest] test cases:`/`Status:` lines
        // verbatim, each phase's wall seconds (already in `phases`), the
        // final ninja summary line + error count for a build -- and, only
        // when the job did not come out clean, a bounded failure excerpt.
        // `tail=true` restores the old full shape. The log file on disk and
        // the stored row/summary_json are untouched.
        struct CompactLogEvidence
        {
            std::vector<std::string> doctest_lines;
            std::string build_summary_line;
            int error_count = 0;
            std::vector<std::string> failing_tests;
            std::map<std::string, std::string> failing_reasons; // failing case -> why, when not an assertion failure ("timeout")
            std::vector<std::string> excerpt;
        };

        constexpr std::size_t kCompactDoctestLinesMax = 8;
        constexpr std::size_t kCompactLineBytes = 300;
        constexpr std::size_t kCompactFailingTestsMax = 10;
        constexpr std::size_t kCompactExcerptLines = 40;
        constexpr std::size_t kCompactExcerptLeadLines = 5;
        constexpr std::size_t kCompactExcerptBytes = 4096;

        [[nodiscard]] bool compact_line_is_error(std::string_view line)
        {
            return line.find("error:") != std::string_view::npos || line.find("error C") != std::string_view::npos ||
                line.find("fatal error") != std::string_view::npos || line.find("FAILED:") != std::string_view::npos ||
                line.find("ERROR:") != std::string_view::npos;
        }

        // One streaming pass over the job's log (a full doctest run is tens
        // of MB -- never held whole in memory). `want_excerpt` also builds
        // the failure excerpt: kCompactExcerptLeadLines before the first
        // error-looking line through kCompactExcerptLines lines total, or the
        // log's last lines when nothing looks like an error (a crash), all
        // held to kCompactExcerptBytes.
        [[nodiscard]] CompactLogEvidence scan_compact_log_evidence(const std::filesystem::path& log_path, bool want_excerpt)
        {
            CompactLogEvidence out;
            std::ifstream file(log_path, std::ios::binary);
            if (!file.is_open())
            {
                return out;
            }
            std::deque<std::string> ring;
            std::vector<std::string> excerpt;
            bool excerpt_started = false;
            std::string last_ninja;
            std::string last_progress;
            DoctestFailedCaseTracker failed_cases;
            std::string raw;
            while (std::getline(file, raw))
            {
                if (!raw.empty() && raw.back() == '\r')
                {
                    raw.pop_back();
                }
                if (raw.size() > kCompactLineBytes * 4)
                {
                    raw.resize(kCompactLineBytes * 4);
                }
                std::string line = cap_log_line(sanitize_utf8_lossy(raw), kCompactLineBytes);
                if (line.find("[doctest] test cases:") != std::string::npos || line.find("[doctest] Status:") != std::string::npos)
                {
                    if (out.doctest_lines.size() < kCompactDoctestLinesMax)
                    {
                        out.doctest_lines.push_back(line);
                    }
                }
                if (line.starts_with("ninja:"))
                {
                    last_ninja = line;
                }
                else if (line.size() > 3 && line[0] == '[' && std::isdigit(static_cast<unsigned char>(line[1])) != 0)
                {
                    const auto close = line.find(']');
                    if (close != std::string::npos && line.find('/') < close)
                    {
                        last_progress = line;
                    }
                }
                if (auto failed = failed_cases.feed(line);
                    failed && out.failing_tests.size() < kCompactFailingTestsMax &&
                    std::find(out.failing_tests.begin(), out.failing_tests.end(), *failed) == out.failing_tests.end())
                {
                    out.failing_tests.push_back(std::move(*failed));
                }
                // A case that exceeded its time limit has 0 failed assertions: name it, reason "timeout".
                if (auto timed_out = failed_cases.timed_out_case(line))
                {
                    if (std::find(out.failing_tests.begin(), out.failing_tests.end(), *timed_out) == out.failing_tests.end() &&
                        out.failing_tests.size() < kCompactFailingTestsMax)
                    {
                        out.failing_tests.push_back(*timed_out);
                    }
                    if (std::find(out.failing_tests.begin(), out.failing_tests.end(), *timed_out) != out.failing_tests.end())
                    {
                        out.failing_reasons[*timed_out] = "timeout";
                    }
                }
                const bool is_error = compact_line_is_error(line);
                if (is_error)
                {
                    ++out.error_count;
                }
                if (want_excerpt)
                {
                    if (excerpt_started)
                    {
                        if (excerpt.size() < kCompactExcerptLines)
                        {
                            excerpt.push_back(line);
                        }
                    }
                    else if (is_error)
                    {
                        excerpt_started = true;
                        excerpt.assign(ring.begin(), ring.end());
                        excerpt.push_back(line);
                    }
                    ring.push_back(std::move(line));
                    if (ring.size() > kCompactExcerptLeadLines)
                    {
                        ring.pop_front();
                    }
                }
            }
            out.build_summary_line = !last_ninja.empty() ? last_ninja : last_progress;
            if (want_excerpt)
            {
                if (!excerpt_started)
                {
                    // Nothing looked like an error (a crash, a kill): the
                    // last lines are the best evidence there is.
                    std::deque<std::string> last;
                    file.clear();
                    file.seekg(0, std::ios::beg);
                    while (std::getline(file, raw))
                    {
                        if (!raw.empty() && raw.back() == '\r')
                        {
                            raw.pop_back();
                        }
                        if (raw.size() > kCompactLineBytes * 4)
                        {
                            raw.resize(kCompactLineBytes * 4);
                        }
                        last.push_back(cap_log_line(sanitize_utf8_lossy(raw), kCompactLineBytes));
                        if (last.size() > 30)
                        {
                            last.pop_front();
                        }
                    }
                    excerpt.assign(last.begin(), last.end());
                }
                std::size_t total = 0;
                std::size_t keep = 0;
                for (const auto& line : excerpt)
                {
                    if (total + line.size() + 1 > kCompactExcerptBytes)
                    {
                        break;
                    }
                    total += line.size() + 1;
                    ++keep;
                }
                excerpt.resize(keep);
                out.excerpt = std::move(excerpt);
            }
            return out;
        }

        // The doctestLines a job recorded in its own summary
        // (top-level summaries only), capped and UTF-8 clean; nullopt when the
        // summary carries none (a legacy run or an older row: the log scan).
        // Shared by the compact status/wait response and verdict_json below.
        [[nodiscard]] std::optional<std::vector<std::string>> recorded_doctest_lines_from_summary(const nlohmann::json& summary)
        {
            if (!summary.is_object())
            {
                return std::nullopt;
            }
            const auto it = summary.find("doctestLines");
            if (it == summary.end() || !it->is_array())
            {
                return std::nullopt;
            }
            std::vector<std::string> lines;
            for (const auto& line : *it)
            {
                if (line.is_string() && lines.size() < kCompactDoctestLinesMax)
                {
                    lines.push_back(cap_log_line(sanitize_utf8_lossy(line.get<std::string>()), kCompactLineBytes));
                }
            }
            return lines;
        }

        // A terminal job that did not come out clean: worth a failure
        // excerpt by default, so a red is diagnosable without a second call.
        [[nodiscard]] bool compact_row_needs_excerpt(const Storage::BuildJobRow& row)
        {
            if (!is_terminal_build_status(row.status))
            {
                return false;
            }
            const bool verdict_bad = row.verdict == "red" || row.verdict == "crashed" || row.verdict == "failed" || row.verdict == "inconclusive";
            return row.status != "succeeded" || verdict_bad || (row.exit_code.has_value() && *row.exit_code != 0);
        }

        // A job id always comes back immediately; `wait`
        // (seconds, clamped to [0, kBuildWaitMaxSeconds]) long-polls for
        // the terminal status in the SAME call, same "release
        // dispatch_mutex_ for the sleep, re-fetch fresh every tick" shape
        // orchestrator(action="wait")'s own session_state loop already
        // uses (ToolsOrchestrator.cpp).
        //
        // This ONE implementation (every bounded wait on this tool — the
        // run actions' `wait`, status/cancel's `wait`, and
        // action="wait" — goes through it) is extended with:
        //  - `until` ("terminal", the default and the old behavior, or
        //    "running": stop as soon as the job has LEFT 'queued' — running
        //    or any terminal status both satisfy it, so a job that started
        //    and finished between two ticks never strands the caller);
        //  - message interruption, same interrupt-and-send window
        //    orchestrator(action="wait") opens: when the
        //    CALLING session has one and a message arrives for it, return
        //    early with reason="message" and the message text(s);
        //  - a `reason` discriminant on every response: the job's own
        //    status when `until` was satisfied, "timeout", "message", or
        //    "poll" (no wait requested at all — a plain status read).
        //
        // DISPATCH_MUTEX_: the ENTIRE loop runs under ONE UnlockForSlowIo
        // — nothing inside it touches deps.db or anything else
        // dispatch_mutex_ guards: every DB read is write_queue.submit(...)
        // .get() on the writer's own connection, the wait window lives
        // behind AgentSessionRegistry's own mutex_ (or an HTTP round trip
        // to the daemon's), BuildJobScheduler (queuePosition) and
        // BuildWaiterTracker have their own mutexes. Previously only the
        // poll and the sleep were released individually; one scope makes
        // "no sleep/block in here ever holds dispatch_mutex_" true by
        // construction for every new blocking call this task adds too
        // (enter_wait/take_wait_messages/exit_wait, the leftover
        // re-delivery), rather than something each call site must
        // remember.
        [[nodiscard]] std::expected<nlohmann::json, Error> wait_for_build_job(
            ToolDeps& deps, const std::string& job_id, int wait_seconds, std::string_view until = "terminal", bool include_tail = false)
        {
            UnlockForSlowIo unlocked(deps.dispatch_mutex_held_by_caller, deps.note_dispatch_unlocked_ms, deps.dispatch_holder_for_caller);
            // This whole-loop unlocked window is
            // DESIGNED to last up to wait_seconds — tell the hang watchdog's
            // slow-io category so it only speaks up once the wait overruns
            // its own promise.
            unlocked.expect_up_to(std::chrono::seconds{std::max(0, wait_seconds)});

            auto poll = [&]() -> std::expected<Storage::BuildJobRow, Error> {
                auto polled = deps.write_queue.submit([&](Storage::Database& db) { return Storage::get_build_job(db, job_id); }).get();
                if (!polled)
                {
                    return std::unexpected(make_internal_error(polled.error().message));
                }
                if (!polled->has_value())
                {
                    return std::unexpected(make_invalid_params("build: unknown jobId \"" + job_id + "\""));
                }
                return std::move(**polled);
            };
            // until="next": satisfied as soon as
            // this queued gate job's own ticket is the HEAD of the machine-
            // wide queue ("you are next"), or once it has left 'queued'.
            auto gate_head = [&](const Storage::BuildJobRow& row) {
                if (until != "next" || row.status != "queued" || !row_takes_gate_lock(row))
                {
                    return false;
                }
                return find_job_gate_ticket(read_live_gate_tickets(), row.job_id) == 0;
            };
            auto satisfies = [&](const Storage::BuildJobRow& row) {
                return is_terminal_build_status(row.status) || ((until == "running" || until == "next") && row.status != "queued") ||
                    gate_head(row);
            };
            auto satisfied_reason = [&](const Storage::BuildJobRow& row) {
                return row.status == "queued" ? std::string("next") : row.status;
            };
            // set once the long-poll slot below turns out
            // over budget; make_result reports it on a timeout.
            bool build_wait_yielded = false;
            // `messages` are the DETAILED wait-window
            // entries; a non-empty set is rendered by WaitInbound.cpp's
            // render_wait_messages, the SAME shape orchestrator(action=wait)
            // returns: ACTION_REQUIRED leading the text content,
            // messages[] as {text, attachments, from?, fromRole?, threadId?}
            // (was plain strings), top-level from/fromRole/threadId when
            // uniform, and redelivered/redelivery for a guard re-delivery.
            auto make_result = [&](const Storage::BuildJobRow& row, const std::string& reason, const std::vector<WaitMessage>& messages,
                                   const std::vector<std::string>& own_notifications, const SenderRoles& roles = {},
                                   const WaitRedelivery* redelivery = nullptr) {
                const bool timed_out = reason == "timeout";
                std::optional<WaitMessageRendering> rendered;
                if (!messages.empty())
                {
                    rendered = render_wait_messages(messages, roles, redelivery);
                }
                std::string text = rendered ? rendered->header : std::string{};
                text += "build job " + row.job_id + " action=" + row.action + " status=" + row.status + " reason=" + reason;
                if (timed_out)
                {
                    text += " (wait timed out, still " + row.status + ")";
                }
                if (rendered)
                {
                    text += "\n" + rendered->body_line;
                }
                text += "\n";
                nlohmann::json structured = build_job_row_json(row);
                // LIVE OUTPUT on EVERY return of
                // every wait/status/run call: why a queued job is still
                // queued, and the job log's own last lines (read fresh from
                // the file the job thread is writing, so a caller can watch
                // a running suite the way it watches a bash run). File I/O
                // is fine here: this whole function runs under one
                // UnlockForSlowIo (see the comment above).
                const auto queue_reason = build_job_queue_reason(row, structured.at("slotPosition").get<int>());
                structured["queueReason"] = queue_reason.has_value() ? nlohmann::json(*queue_reason) : nlohmann::json(nullptr);
                if (queue_reason)
                {
                    text += "queued: " + *queue_reason + "\n";
                }
                if (structured.at("youAreNext").get<bool>())
                {
                    // GATE-FIFO: the head of the queue.
                    text += "you are next: head of the machine-wide gate queue (queuePosition 1)\n";
                }
                if (include_tail)
                {
                    BuildLogTail tail;
                    if (!row.log_path.empty())
                    {
                        tail = read_build_log_tail(kaarne::path_from_utf8(row.log_path));
                    }
                    if (tail.lines.empty() && structured.at("summary").is_object() && structured.at("summary").contains("tail") &&
                        structured.at("summary").at("tail").is_array())
                    {
                        // The log file is gone (pruned) or was never written (a
                        // spawn failure) -- the row's own persisted tail is the
                        // next best thing, same caps.
                        std::string joined_tail;
                        for (const auto& line : structured.at("summary").at("tail"))
                        {
                            if (line.is_string())
                            {
                                joined_tail += line.get<std::string>() + "\n";
                            }
                        }
                        tail.lines =split_and_cap_log_lines(joined_tail, kBuildLastLinesMax, kBuildLastLinesMaxLineBytes, kBuildLastLinesMaxTotalBytes, tail.truncated);
                    }
                    structured["lastLines"] = tail.lines;
                    structured["lastLinesTruncated"] = tail.truncated;
                    structured["logSize"] = tail.size;
                    if (!tail.lines.empty())
                    {
                        text += "--- last " + std::to_string(tail.lines.size()) + " line(s) of the job log ---\n";
                        for (const auto& line : tail.lines)
                        {
                            text += line + "\n";
                        }
                    }
                }
                else
                {
                    // COMPACT default (cut c): no tail, no summary.tail /
                    // summary.phases (`phases` carries the same records at the
                    // top level). A terminal job carries its evidence lines;
                    // one that did not come out clean also a bounded excerpt.
                    // The doctestLines the job itself recorded
                    // (top-level summaries only, see run_job_to_completion);
                    // absent on a legacy run or an older row: the log scan below.
                    std::optional<std::vector<std::string>> recorded_doctest_lines;
                    if (structured.at("summary").is_object())
                    {
                        recorded_doctest_lines = recorded_doctest_lines_from_summary(structured["summary"]);
                        structured["summary"].erase("tail");
                        structured["summary"].erase("phases");
                        structured["summary"].erase("doctestLines");
                    }
                    std::error_code size_ec;
                    const std::uint64_t log_size = row.log_path.empty()
                        ? 0
                        : std::filesystem::file_size(kaarne::path_from_utf8(row.log_path), size_ec);
                    structured["logSize"] = size_ec ? 0 : log_size;
                    if (is_terminal_build_status(row.status) && !row.log_path.empty())
                    {
                        const bool excerpt = compact_row_needs_excerpt(row);
                        auto evidence = scan_compact_log_evidence(kaarne::path_from_utf8(row.log_path), excerpt);
                        if (recorded_doctest_lines)
                        {
                            evidence.doctest_lines = *recorded_doctest_lines;
                        }
                        text += "log: " + row.log_path + "\n";
                        if (!evidence.doctest_lines.empty())
                        {
                            structured["doctestLines"] = evidence.doctest_lines;
                            for (const auto& line : evidence.doctest_lines)
                            {
                                text += line + "\n";
                            }
                        }
                        if (structured.at("phases").is_array() && !structured.at("phases").empty())
                        {
                            std::string phase_line = "phases:";
                            for (const auto& record : structured.at("phases"))
                            {
                                if (!record.is_object() || !record.contains("durationSec") || !record.at("durationSec").is_number())
                                {
                                    continue;
                                }
                                std::ostringstream seconds;
                                seconds << std::fixed << std::setprecision(1) << record.at("durationSec").get<double>();
                                phase_line += " " + record.value("name", std::string("?")) + "=" + seconds.str() + "s(" +
                                    record.value("status", std::string("?")) + ")";
                            }
                            text += phase_line + "\n";
                        }
                        // The watchdog line the job recorded (summary.watchdog
                        // = {step, line}); `phases` is dropped from the compact
                        // summary, so it also gets a top-level structured key.
                        if (structured.at("summary").is_object())
                        {
                            if (const auto it = structured["summary"].find("watchdog");
                                it != structured["summary"].end() && it->is_object() && it->value("line", std::string()).size() > 0)
                            {
                                const std::string watchdog_step = it->value("step", std::string("?"));
                                const std::string watchdog_line = cap_log_line(sanitize_utf8_lossy(it->value("line", std::string())), kCompactLineBytes);
                                structured["watchdog"] = nlohmann::json{{"step", watchdog_step}, {"line", watchdog_line}};
                                text += "watchdog: " + watchdog_step + ": " + watchdog_line + "\n";
                            }
                        }
                        // A gate job's web phase: its node totals and,
                        // when it was not green, the failing web tests by name.
                        if (row.action != "webtest" && structured.at("summary").is_object())
                        {
                            const auto& job_summary = structured.at("summary");
                            if (const auto it = job_summary.find("webSummary"); it != job_summary.end() && it->is_object())
                            {
                                text += "web: tests " + std::to_string(it->value("tests", 0)) + " | pass " + std::to_string(it->value("pass", 0)) +
                                    " | fail " + std::to_string(it->value("fail", 0)) + " | cancelled " + std::to_string(it->value("cancelled", 0)) + "\n";
                            }
                            if (const auto it = job_summary.find("webFailingTests"); it != job_summary.end() && it->is_array() && !it->empty())
                            {
                                text += "web failing tests:";
                                for (const auto& name : *it)
                                {
                                    if (name.is_string())
                                    {
                                        text += " | " + cap_log_line(sanitize_utf8_lossy(name.get<std::string>()), kCompactLineBytes);
                                    }
                                }
                                text += "\n";
                            }
                        }
                        if (row.action != "test" && row.action != "webtest")
                        {
                            structured["buildSummary"] = evidence.build_summary_line.empty() ? nlohmann::json(nullptr)
                                                                                             : nlohmann::json(evidence.build_summary_line);
                            structured["errorCount"] = evidence.error_count;
                            text += "build: " + (evidence.build_summary_line.empty() ? std::string("(no ninja summary line)") : evidence.build_summary_line) +
                                " | errors=" + std::to_string(evidence.error_count) + "\n";
                        }
                        if (excerpt)
                        {
                            structured["failingTests"] = evidence.failing_tests;
                            if (!evidence.failing_reasons.empty())
                            {
                                structured["failingTestReasons"] = evidence.failing_reasons;
                            }
                            structured["failureExcerpt"] = evidence.excerpt;
                            if (!evidence.failing_tests.empty())
                            {
                                text += "failing tests:";
                                for (const auto& name : evidence.failing_tests)
                                {
                                    text += " | " + name;
                                    if (const auto reason = evidence.failing_reasons.find(name); reason != evidence.failing_reasons.end())
                                    {
                                        text += " [" + reason->second + "]";
                                    }
                                }
                                text += "\n";
                            }
                            text += "--- failure excerpt (" + std::to_string(evidence.excerpt.size()) + " line(s)) ---\n";
                            for (const auto& line : evidence.excerpt)
                            {
                                text += line + "\n";
                            }
                        }
                        text += "(log tail omitted -- pass tail=true for the last 40 lines)\n";
                    }
                }
                // A
                // running test job's `[n/total]` counter, parsed from the
                // log bytes appended since the previous tick (a cursor, not
                // a rescan), on EVERY status/wait return -- a wait that
                // times out or is interrupted still tells the caller how far
                // the suite got. Fields are always present (null when not
                // known) so a poller needs no key-existence check.
                {
                    const auto progress = build_job_case_progress(row, [&]() {
                        auto history = deps.write_queue
                                           .submit([](Storage::Database& db) { return Storage::list_build_jobs(db, std::nullopt, std::nullopt, 60); })
                                           .get();
                        return history ? std::move(*history) : std::vector<Storage::BuildJobRow>{};
                    });
                    structured["casesDone"] = progress.reported ? nlohmann::json(progress.cases_done) : nlohmann::json(nullptr);
                    structured["casesTotal"] = progress.reported ? nlohmann::json(progress.cases_total) : nlohmann::json(nullptr);
                    structured["phaseEtaSec"] = progress.phase_eta_sec ? nlohmann::json(*progress.phase_eta_sec) : nlohmann::json(nullptr);
                    if (structured["phase"].is_null() && !progress.phase.empty())
                    {
                        structured["phase"] = progress.phase;
                    }
                    if (progress.reported)
                    {
                        text += "progress: " + (progress.phase.empty() ? std::string("tests") : "phase " + progress.phase) + " case " +
                            std::to_string(progress.cases_done) + "/" + std::to_string(progress.cases_total) +
                            (progress.phase_eta_sec ? " · phase ETA ~" + std::to_string(*progress.phase_eta_sec) + " s" : std::string()) + "\n";
                    }
                }
                // A 'running' row whose recorded process is
                // gone is a job whose host died with it (nothing left to
                // finish the row); say so from the recorded osPid itself.
                if (row.status == "running" && row.os_pid.has_value())
                {
                    structured["osPidAlive"] = Orchestrator::os_process_is_alive(*row.os_pid);
                }
                structured["timedOut"] = timed_out;
                structured["reason"] = reason;
                structured["until"] = std::string(until);
                if (timed_out && build_wait_yielded)
                {
                    text += "yielded early: the daemon's HTTP workers are busy with other long waits, so this wait was cut to "
                        + std::to_string(Storage::kLongPollYieldSlice.count())
                        + "ms to keep launch/report responsive -- the job is fine; re-issue this wait\n";
                    structured["yielded"] = true;
                }
                if (rendered)
                {
                    structured.update(rendered->fields);
                }
                if (!own_notifications.empty())
                {
                    // This job's OWN started/finished lines that landed in
                    // the caller's wait window while it was polling this
                    // very job — consumed here (redundant with the row this
                    // response already carries), never a reason="message"
                    // interruption, surfaced so nothing is silently eaten.
                    structured["notifications"] = own_notifications;
                }
                return tool_result(std::move(text), std::move(structured));
            };

            // Validates jobId BEFORE any wait window is opened (an unknown
            // id never touches the caller's mailbox at all), and IS the
            // whole answer when no wait was requested.
            {
                auto row = poll();
                if (!row)
                {
                    return std::unexpected(std::move(row).error());
                }
                // The GUARD -- a REAL wait (wait>0)
                // by a session that was handed a wait-channel message it has
                // not acknowledged yet re-delivers it immediately (bounded,
                // Storage::kInboundMaxRedeliveries per message), before the
                // job's own state is even considered: same rule as
                // orchestrator(action=wait), so an agent cannot dodge an
                // instruction by switching which wait it calls. A plain
                // status poll (wait<=0) is never affected. This whole
                // function already runs under ONE UnlockForSlowIo, hence
                // release_dispatch=false (a nested unlock would be wrong).
                if (wait_seconds > 0 && deps.own_agent_session_id && !deps.own_agent_session_id->empty())
                {
                    SenderRoles roles;
                    if (auto redelivery = take_wait_redelivery(deps, *deps.own_agent_session_id, /*release_dispatch=*/false, roles))
                    {
                        return make_result(*row, "message", redelivery->messages, {}, roles, &*redelivery);
                    }
                }
                if (wait_seconds <= 0 || satisfies(*row))
                {
                    return make_result(*row, satisfies(*row) ? satisfied_reason(*row) : std::string("poll"), {}, {});
                }
            }

            const std::string own_session = deps.own_agent_session_id.value_or(std::string{});
            const SessionMailboxRoute route = mailbox_route_for(deps, own_session);
            const bool interruptible = route.usable();
            const std::string own_prefix = build_job_notification_prefix(job_id);

            // Declared BEFORE the window guard below so it is released
            // (explicitly, in finish()) and destroyed AFTER the window
            // closes — see BuildWaiterTracker's own never-lost argument.
            BuildWaiterRegistration waiter(job_id, own_session);

            // Same RAII shape as ToolsOrchestrator.cpp's own
            // WaitRegistrationGuard: the window is closed on EVERY return
            // path, and any leftover message (one that landed after the
            // last take, before this closes) is re-delivered through the
            // ordinary queue_message path, never dropped — this job's own
            // notification lines included (a redundant follow-up in that
            // narrow race beats a lost one).
            struct WindowGuard
            {
                const SessionMailboxRoute& route;
                bool open = false;
                ~WindowGuard()
                {
                    if (!open)
                    {
                        return;
                    }
                    for (auto& text : route_exit_wait(route))
                    {
                        (void)route_queue_message(route, text);
                    }
                }
            } window{route};
            // A receipt-publishing (Codex)
            // calling session reserves from its owner's receipt mailbox
            // INSTEAD of opening the window above; its own-job notification
            // lines stay reserved until the final response publishes them.
            // Every other caller (Claude included) takes the unchanged
            // route_enter_wait below. Declared after `window` so it closes
            // (unpublished claims only) before the window guard runs.
            struct CodexHandoffGuard
            {
                const SessionMailboxRoute& route;
                std::optional<std::string> handle;
                bool published = false;
                ~CodexHandoffGuard()
                {
                    if (handle && !published)
                    {
                        route_close_tool_wait(route, *handle);
                    }
                }
            } codex_handoff{route};
            if (interruptible)
            {
                // A failed row read falls back to the ordinary window (never a
                // new failure mode for a Claude wait).
                auto own = deps.write_queue.submit([&](Storage::Database& db) { return Storage::get_agent_session(db, own_session); }).get();
                if (own && own->has_value() && Orchestrator::normalize_harness_key((*own)->harness).value_or("") == "codex")
                {
                    auto opened = route_open_tool_wait(route, std::chrono::seconds(std::max(1, wait_seconds)));
                    if (opened)
                    {
                        codex_handoff.handle = std::move(*opened);
                    }
                    else if (opened.error().code != static_cast<int>(Orchestrator::AgentSessionRegistry::ToolWaitErrorKind::Unsupported))
                    {
                        return std::unexpected(make_internal_error("build wait: " + opened.error().message));
                    }
                }
            }
            if (interruptible && !codex_handoff.handle)
            {
                route_enter_wait(route, std::chrono::system_clock::now() + std::chrono::seconds(wait_seconds));
                window.open = true;
            }

            std::vector<std::string> own_notifications;
            // The one exit path: release the waiter registration FIRST,
            // then re-read the row (never-lost argument), then build the
            // response. A timeout whose final re-read shows `until` now
            // satisfied is reported as satisfied, not as a timeout.
            auto finish = [&](std::string reason, const std::vector<WaitMessage>& messages, const SenderRoles& roles = {})
                -> std::expected<nlohmann::json, Error> {
                waiter.release();
                auto row = poll();
                if (!row)
                {
                    return std::unexpected(std::move(row).error());
                }
                if (reason != "message")
                {
                    reason = satisfies(*row) ? satisfied_reason(*row) : std::string("timeout");
                }
                auto result = make_result(*row, reason, messages, own_notifications, roles);
                if (!codex_handoff.handle)
                {
                    return result;
                }
                // Publish only what the owner prepared (every
                // reserved message + own notification transferred, receipt
                // _meta attached); an Error publishes nothing.
                auto prepared = route_prepare_tool_result(route, *codex_handoff.handle, result);
                if (!prepared)
                {
                    return std::unexpected(make_internal_error("build wait: " + prepared.error().message));
                }
                codex_handoff.published = true;
                return prepared;
            };

            const auto loop_start = Orchestrator::Clock::now(); // test-injectable clock (ClockSeam.hpp) -- steady_clock unless a test installed a FakeClock
            // The same long-poll
            // admission orchestrator(action=wait) applies (ToolsOrchestrator
            // .cpp, Storage::LongPollSlot's own comment): only a wait
            // running ON a daemon HTTP worker counts; past the budget this
            // one call is cut to kLongPollYieldSlice and says `yielded`.
            const Storage::LongPollSlot long_poll_slot;
            build_wait_yielded = !long_poll_slot.admitted() && std::chrono::seconds(wait_seconds) > Storage::kLongPollYieldSlice;
            const auto deadline = loop_start
                + (build_wait_yielded ? std::chrono::duration_cast<std::chrono::steady_clock::duration>(Storage::kLongPollYieldSlice)
                                      : std::chrono::duration_cast<std::chrono::steady_clock::duration>(std::chrono::seconds(wait_seconds)));
            for (;;)
            {
                std::vector<WaitMessage> foreign_messages;
                if (codex_handoff.handle)
                {
                    // The owner returns the registration's
                    // COMPLETE reservation each tick, so own notifications
                    // are rebuilt (not appended) -- each stays reserved, and
                    // is published exactly once, by the final response.
                    auto reserved = route_reserve_tool_wait(route, *codex_handoff.handle);
                    if (!reserved)
                    {
                        return std::unexpected(make_internal_error("build wait: " + reserved.error().message));
                    }
                    own_notifications.clear();
                    for (auto& message : *reserved)
                    {
                        if (message.text.starts_with(own_prefix))
                        {
                            own_notifications.push_back(std::move(message.text));
                        }
                        else
                        {
                            foreign_messages.push_back(WaitMessage{
                                .text = std::move(message.text), .attachments = {}, .from = std::move(message.from), .thread_id = std::move(message.thread_id)});
                        }
                    }
                }
                else if (interruptible)
                {
                    for (auto& message : route_take_wait_messages_detailed(route))
                    {
                        if (message.text.starts_with(own_prefix))
                        {
                            own_notifications.push_back(std::move(message.text));
                        }
                        else
                        {
                            foreign_messages.push_back(std::move(message));
                        }
                    }
                }
                auto row = poll();
                if (!row)
                {
                    return std::unexpected(std::move(row).error());
                }
                if (!foreign_messages.empty())
                {
                    // Tracked as unacknowledged (a known
                    // sender only) so the next wait re-delivers it until acked.
                    const SenderRoles roles = record_wait_delivery(deps, own_session, foreign_messages, /*release_dispatch=*/false);
                    return finish("message", foreign_messages, roles);
                }
                if (satisfies(*row))
                {
                    return finish(satisfied_reason(*row), {});
                }
                if (Orchestrator::Clock::now() >= deadline)
                {
                    return finish("timeout", {});
                }
                // Same adaptive shape as orchestrator wait's own
                // adaptive_wait_poll_interval: responsive
                // for the first 10s, then a gentler 1s tick — a 900s wait
                // at a flat 200ms would be 4500 writer-queue round trips
                // for nothing. Never past the deadline.
                const auto elapsed = Orchestrator::Clock::now() - loop_start;
                auto interval = elapsed < std::chrono::seconds(10) ? std::chrono::milliseconds(200) : std::chrono::milliseconds(1000);
                const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - Orchestrator::Clock::now());
                if (remaining < interval)
                {
                    interval = std::max(remaining, std::chrono::milliseconds(1));
                }
                Orchestrator::Clock::sleep(interval);
            }
        }

        [[nodiscard]] int clamp_wait_argument(const nlohmann::json& arguments)
        {
            int wait_seconds = 0;
            if (arguments.contains("wait") && arguments.at("wait").is_number_integer())
            {
                wait_seconds = arguments.at("wait").get<int>();
            }
            return std::clamp(wait_seconds, 0, kBuildWaitMaxSeconds);
        }

        // "terminal" (default) | "running".
        [[nodiscard]] std::expected<std::string, Error> parse_until_argument(const nlohmann::json& arguments, std::string_view action_name)
        {
            if (!arguments.contains("until") || arguments.at("until").is_null())
            {
                return std::string("terminal");
            }
            if (!arguments.at("until").is_string())
            {
                return std::unexpected(make_invalid_params("build action=\"" + std::string(action_name) + "\": `until` must be a string"));
            }
            std::string until = arguments.at("until").get<std::string>();
            if (until != "terminal" && until != "running" && until != "next")
            {
                return std::unexpected(make_invalid_params(
                    "build action=\"" + std::string(action_name) + "\": `until` must be \"terminal\" (default — succeeded|failed|"
                    "cancelled|orphaned|orphaned-alive), \"running\" (the job has left the queue) or \"next\" (the job is the head of the "
                    "machine-wide gate queue, or has left the queue), got \"" + until + "\""));
            }
            return until;
        }

        // `tail` (boolean, default
        // false): true restores the full log tail (`lastLines`,
        // `summary.tail`) on a per-job response; the compact default carries
        // only the evidence lines (+ a failure excerpt on a non-clean job).
        [[nodiscard]] std::expected<bool, Error> parse_tail_argument(const nlohmann::json& arguments, std::string_view action_name)
        {
            if (!arguments.contains("tail") || arguments.at("tail").is_null())
            {
                return false;
            }
            if (!arguments.at("tail").is_boolean())
            {
                return std::unexpected(make_invalid_params("build action=\"" + std::string(action_name) + "\": `tail` must be a boolean"));
            }
            return arguments.at("tail").get<bool>();
        }

        // action="wait"'s own timeout: `timeoutSec` (the task's own
        // spelling), `timeoutSeconds` (orchestrator wait's preferred
        // spelling — accepted too, same lesson as for that
        // tool: an unrecognized key is silently ignored by this schema, so
        // accept every spelling a caller would plausibly send), or `wait`
        // (every other action's spelling). First present wins in that
        // order; absent → kBuildWaitActionDefaultSeconds; clamped to
        // [0, kBuildWaitMaxSeconds].
        [[nodiscard]] int wait_action_timeout_argument(const nlohmann::json& arguments)
        {
            for (const char* key : {"timeoutSec", "timeoutSeconds", "wait"})
            {
                if (arguments.contains(key) && arguments.at(key).is_number_integer())
                {
                    return std::clamp(arguments.at(key).get<int>(), 0, kBuildWaitMaxSeconds);
                }
            }
            return kBuildWaitActionDefaultSeconds;
        }

        // ------------------------------------------------------------------
        // The four job-spawning actions (one handler, parameterized by
        // which kaarne-build.bat/.sh mode it runs) + action="status".
        // ------------------------------------------------------------------

        [[nodiscard]] std::expected<nlohmann::json, Error> handle_build_run_action(
            ToolDeps& deps, const nlohmann::json& arguments, const CallContext&, std::string_view action_name)
        {
            auto caller = resolve_build_caller_context(deps, arguments, action_name);
            if (!caller)
            {
                return std::unexpected(std::move(caller).error());
            }
            // BUDGET + FREE-SPACE FLOOR: below the free-space floor a NEW
            // build/test job is refused before any row, log or scratch folder exists, naming the free bytes and the
            // floor. webtest (no build output), status/wait/cancel/attest/reserve/renew and every running job are not
            // touched. Two GetDiskFreeSpaceEx probes; no lock of this tool is held for them.
            if (action_name == "configure" || action_name == "build" || action_name == "test" || action_name == "all")
            {
                if (auto refused = Orchestrator::refuse_new_work_below_free_space_floor(
                        "build action=\"" + std::string(action_name) + "\"", deps.database_path))
                {
                    return std::unexpected(make_forbidden(std::move(*refused)));
                }
            }

            auto targets = optional_field<std::vector<std::string>>(arguments, "targets", {});
            if (!targets)
            {
                return std::unexpected(std::move(targets).error());
            }
            const int wait_seconds = clamp_wait_argument(arguments);
            auto until = parse_until_argument(arguments, action_name);
            if (!until)
            {
                return std::unexpected(std::move(until).error());
            }
            // started/finished notifications to
            // the calling session are ON by default; `notify:false` opts a
            // single job out (e.g. a caller that will sit in its own
            // `build action="wait"` anyway and wants no follow-up at all).
            auto notify = invalid_params(optional_field<bool>(arguments, "notify", true), "build: `notify` must be a boolean");
            if (!notify)
            {
                return std::unexpected(std::move(notify).error());
            }
            auto include_tail = parse_tail_argument(arguments, action_name);
            if (!include_tail)
            {
                return std::unexpected(std::move(include_tail).error());
            }
            // `scope` ("web" default | "browser", webtest only)
            // and `repeat` (integer, scope="browser" only; clamped below to
            // 1..webTest.browser.maxRepeat once the profile is resolved).
            bool browser_scope = false;
            std::optional<int> requested_repeat;
            bool requested_all = false; // `all` (bool, scope="browser" only)
            // The Implementer tier (docs/build-test-scopes.md) --
            // `test` takes `scope` "quick" | "touched" (omitted = the full gate).
            TestScope::Kind test_scope = TestScope::Kind::Full;
            if (arguments.contains("scope") && !arguments.at("scope").is_null() && action_name == "test")
            {
                const auto& scope_arg = arguments.at("scope");
                const auto kind = scope_arg.is_string() ? TestScope::parse_kind(scope_arg.get<std::string>()) : std::nullopt;
                if (!kind)
                {
                    return std::unexpected(make_invalid_params(
                        "build action=\"test\": `scope` must be \"quick\" (the reviewed quick set + touched web files), \"touched\" "
                        "(quick + the test files the change impacts) or \"cases\" (exactly the cases `cases` names); omit it for the full gate"));
                }
                test_scope = *kind;
            }
            else if (arguments.contains("scope") && !arguments.at("scope").is_null())
            {
                const auto& scope_arg = arguments.at("scope");
                if (action_name != "webtest")
                {
                    return std::unexpected(make_invalid_params(
                        "build: `scope` applies only to action=\"webtest\" (\"web\" | \"browser\") or action=\"test\" (\"quick\" | \"touched\" | \"cases\" | "
                        "\"area\")"));
                }
                if (!scope_arg.is_string() || (scope_arg.get<std::string>() != "web" && scope_arg.get<std::string>() != "browser"))
                {
                    return std::unexpected(make_invalid_params("build action=\"webtest\": `scope` must be \"web\" (default) or \"browser\""));
                }
                browser_scope = scope_arg.get<std::string>() == "browser";
            }
            // `build` takes NO storage
            // argument (an unknown `storage` is ignored like any other unknown
            // key). A user target starting with "storage=" stays reserved: the
            // restart reconcile reads it back as the job's recorded backend.
            for (const auto& target : *targets)
            {
                if (target.starts_with(kBuildConfigTargetPrefix))
                {
                    return std::unexpected(make_invalid_params("build: target \"" + target + "\" is reserved (\"" +
                        std::string(kBuildConfigTargetPrefix) + "...\" entries are recorded by the build tool itself; pass `config` instead)"));
                }
                if (target.starts_with(BuildStorage::kTargetPrefix))
                {
                    return std::unexpected(make_invalid_params("build: target \"" + target + "\" is reserved (\"" +
                        std::string(BuildStorage::kTargetPrefix) + "...\" entries are recorded by the build tool itself, never passed)"));
                }
            }
            // `base`: the sha/ref the touched
            // set is computed from (a lane Verifier passes the lane tip), and
            // the base_sha of the scope='lane' attestation a green light job
            // records. Only with scope=quick|touched; resolved to a full sha
            // below, once the working dir is known.
            std::string requested_base;
            if (arguments.contains("base") && !arguments.at("base").is_null())
            {
                const auto& base_arg = arguments.at("base");
                if (action_name != "test" || test_scope == TestScope::Kind::Full || test_scope == TestScope::Kind::Cases)
                {
                    return std::unexpected(make_invalid_params(
                        "build: `base` applies only to action=\"test\" with scope=\"quick\"|\"touched\"|\"area\" (the lane tip the touched set and a "
                        "scope=lane attestation are computed against)"));
                }
                if (!base_arg.is_string() || base_arg.get<std::string>().empty() || base_arg.get<std::string>().front() == '-' ||
                    base_arg.get<std::string>().find_first_of("\r\n") != std::string::npos)
                {
                    return std::unexpected(make_invalid_params("build action=\"test\": `base` must be a commit sha or ref (non-empty string)"));
                }
                requested_base = base_arg.get<std::string>();
            }
            // `cases` (a doctest -tc pattern list) is required
            // with action=test scope=cases and refused anywhere else; `repeat`
            // (1..3 rounds) is that scope's second argument. Every refusal is
            // before any row exists.
            std::string requested_cases;
            int cases_repeat = 1;
            if (arguments.contains("cases") && !arguments.at("cases").is_null())
            {
                if (action_name != "test" || test_scope != TestScope::Kind::Cases)
                {
                    return std::unexpected(make_invalid_params("build: `cases` applies only to action=\"test\" with scope=\"cases\""));
                }
                if (!arguments.at("cases").is_string())
                {
                    return std::unexpected(make_invalid_params("build action=\"test\" scope=\"cases\": `cases` must be a string (a doctest -tc pattern list)"));
                }
                requested_cases = arguments.at("cases").get<std::string>();
                if (const std::string why = TestScope::validate_cases_pattern(requested_cases); !why.empty())
                {
                    return std::unexpected(make_invalid_params("build action=\"test\" scope=\"cases\": " + why));
                }
            }
            else if (action_name == "test" && test_scope == TestScope::Kind::Cases)
            {
                return std::unexpected(make_invalid_params(
                    "build action=\"test\" scope=\"cases\": `cases` is required (a doctest -tc pattern list, e.g. \"pg driver*,pg cluster*\")"));
            }
            if (arguments.contains("repeat") && !arguments.at("repeat").is_null() && action_name == "test" && test_scope == TestScope::Kind::Cases)
            {
                const auto& repeat_arg = arguments.at("repeat");
                if (!repeat_arg.is_number_integer() || repeat_arg.get<std::int64_t>() < 1 ||
                    repeat_arg.get<std::int64_t>() > TestScope::kMaxCasesRepeat)
                {
                    return std::unexpected(make_invalid_params("build action=\"test\" scope=\"cases\": `repeat` must be an integer 1.." +
                        std::to_string(TestScope::kMaxCasesRepeat) + " (rounds of the same selection; the first red stops)"));
                }
                cases_repeat = static_cast<int>(repeat_arg.get<std::int64_t>());
            }
            else if (arguments.contains("repeat") && !arguments.at("repeat").is_null())
            {
                if (!browser_scope)
                {
                    return std::unexpected(make_invalid_params(
                        "build: `repeat` applies only to action=\"webtest\" with scope=\"browser\" or action=\"test\" with scope=\"cases\""));
                }
                if (!arguments.at("repeat").is_number_integer())
                {
                    return std::unexpected(make_invalid_params("build action=\"webtest\" scope=\"browser\": `repeat` must be an integer"));
                }
                const auto raw_repeat = arguments.at("repeat").get<std::int64_t>();
                requested_repeat = static_cast<int>(std::clamp<std::int64_t>(raw_repeat, 0, 1'000'000));
            }
            // Area scope: `area` (an area id of
            // the area list) is required with action=test and the area scope, and
            // refused anywhere else; `depth` ("quick" default | "all") likewise
            // only with it. The list itself is read below, once the working dir
            // (and a `base`) is known. Every refusal is before any row exists.
            std::string requested_area;
            TestScope::AreaDepth area_depth = TestScope::AreaDepth::Quick;
            const bool area_scope = action_name == "test" && test_scope == TestScope::Kind::Area;
            if (arguments.contains("area") && !arguments.at("area").is_null())
            {
                if (!area_scope)
                {
                    return std::unexpected(make_invalid_params("build: `area` applies only to action=\"test\" with the area scope"));
                }
                if (!arguments.at("area").is_string())
                {
                    return std::unexpected(make_invalid_params("build action=\"test\", area scope: `area` must be a string (an area id)"));
                }
                requested_area = arguments.at("area").get<std::string>();
                if (const std::string why = TestScope::validate_area_id(requested_area); !why.empty())
                {
                    return std::unexpected(make_invalid_params("build action=\"test\", area scope: " + why));
                }
            }
            else if (area_scope)
            {
                return std::unexpected(make_invalid_params(
                    "build action=\"test\", area scope: `area` is required (an area id, e.g. \"mcp\")"));
            }
            if (arguments.contains("depth") && !arguments.at("depth").is_null())
            {
                if (!area_scope)
                {
                    return std::unexpected(make_invalid_params("build: `depth` applies only to action=\"test\" with the area scope"));
                }
                const auto depth = arguments.at("depth").is_string() ? TestScope::parse_area_depth(arguments.at("depth").get<std::string>()) : std::nullopt;
                if (!depth)
                {
                    return std::unexpected(make_invalid_params("build action=\"test\", area scope: `depth` must be \"quick\" (default: the quick-tagged "
                                                               "cases of the area's files) or \"all\" (every concurrent case of them)"));
                }
                area_depth = *depth;
            }

            if (arguments.contains("all") && !arguments.at("all").is_null())
            {
                if (!browser_scope)
                {
                    return std::unexpected(make_invalid_params("build: `all` applies only to action=\"webtest\" with scope=\"browser\""));
                }
                if (!arguments.at("all").is_boolean())
                {
                    return std::unexpected(make_invalid_params("build action=\"webtest\" scope=\"browser\": `all` must be a boolean"));
                }
                requested_all = arguments.at("all").get<bool>();
            }

            // `file` (one test file under webTest.paths) and `pattern` (a
            // node --test-name-pattern), plain webtest only. Shape is checked here; the file against the profile and
            // the worktree once the profile is resolved. Every refusal is before any row exists.
            std::string requested_file;
            std::string requested_pattern;
            for (const char* key : {"file", "pattern"})
            {
                if (!arguments.contains(key) || arguments.at(key).is_null())
                {
                    continue;
                }
                if (action_name != "webtest" || browser_scope)
                {
                    return std::unexpected(make_invalid_params(std::string("build: `") + key +
                        "` applies only to action=\"webtest\" with the default scope=\"web\" (one test file / a name pattern; the browser "
                        "scope runs its own command)"));
                }
                if (!arguments.at(key).is_string())
                {
                    return std::unexpected(make_invalid_params(std::string("build action=\"webtest\": `") + key + "` must be a string"));
                }
            }
            if (arguments.contains("pattern") && !arguments.at("pattern").is_null())
            {
                requested_pattern = arguments.at("pattern").get<std::string>();
                if (!web_test_pattern_chars_ok(requested_pattern))
                {
                    return std::unexpected(make_invalid_params(
                        "build action=\"webtest\": `pattern` must be 1.." + std::to_string(kWebTestPatternMaxChars) +
                        " characters of letters, digits, space and `_ - . , : / + @ # *` (no quote, `$`, `;`, `&`, `|`, `<`, `>`, `^`, `%`, `!`, "
                        "parentheses or backslash; it cannot start with `-`) -- it is passed to node --test-name-pattern as one argument"));
                }
            }
            if (arguments.contains("file") && !arguments.at("file").is_null())
            {
                requested_file = arguments.at("file").get<std::string>();
            }

            const std::filesystem::path working_path = kaarne::path_from_utf8(caller->working_dir);

            // The profile scan must not be the PLAIN, unbounded
            // kaarne::Build::resolve_build_profile(working_path) run
            // synchronously under dispatch_mutex_: a depth-4 filesystem
            // walk is not "cheap enough not to need UnlockForSlowIo". The
            // same holds for the identical call in
            // ApiRoutes.cpp's GET /api/repos/:id route:
            // scan_for_secondary_markers' recursive walk has no
            // wall-clock bound of its own, only a depth cap, and can run
            // for real seconds under genuine disk-I/O contention —
            // exactly what a fleet of concurrent build/test jobs
            // creates. So: resolve_build_profile_bounded (a hard
            // deadline, default 5s, KAARNE_BUILD_PROFILE_SCAN_DEADLINE_MS)
            // instead of the unbounded resolve_build_profile, and the
            // walk itself runs with dispatch_mutex_ released
            // (unlock_dispatch_for_slow_io's own ToolDeps.hpp pattern,
            // the SAME one this file already uses for head_sha/
            // provisioning/every write_queue submit below). A truncated
            // secondary-marker list here is a harmless degrade — this
            // tool only ever reads `profile.system`, never
            // `profile.secondary` — never a reason to fail the build call
            // itself.
            kaarne::Build::BoundedBuildProfileResult profile_scan;
            {
                UnlockForSlowIo unlocked(deps.dispatch_mutex_held_by_caller, deps.note_dispatch_unlocked_ms, deps.dispatch_holder_for_caller);
                profile_scan = kaarne::Build::resolve_build_profile_bounded(working_path);
            }
            const std::string system_str = kaarne::Build::to_string(profile_scan.profile.system);

            // `targets=["desktop"]` on
            // action=build is the profile's `desktop` step (cargo build of the Tauri
            // shell, copied to the one known artifact place), not a ninja target.
            // Only when the profile has a `desktop` block; any other repo keeps
            // passing "desktop" to ninja untouched.
            const bool wants_desktop_target = action_name == "build" && profile_scan.profile.desktop.has_value() &&
                std::find(targets->begin(), targets->end(), "desktop") != targets->end();
            if (wants_desktop_target && targets->size() != 1)
            {
                return std::unexpected(make_invalid_params(
                    "build action=\"build\": the `desktop` target (.kaarne/build.json \"desktop\") runs on its own -- pass targets=[\"desktop\"] without ninja targets"));
            }
            if (wants_desktop_target && arguments.contains("config") && !arguments.at("config").is_null())
            {
                return std::unexpected(make_invalid_params("build action=\"build\": `config` does not apply to the `desktop` target"));
            }

            // `config`: a named build
            // configuration of the repo's profile (.kaarne/build.json
            // "configurations", e.g. "release"), configure and build only: the
            // gate (test/all) always runs the default configuration, so a
            // Release binary can never be mistaken for the attested Debug one.
            std::string requested_config;
            if (arguments.contains("config") && !arguments.at("config").is_null())
            {
                if (!arguments.at("config").is_string())
                {
                    return std::unexpected(make_invalid_params("build: `config` must be a string (a configuration name of the repo's build profile)"));
                }
                requested_config = arguments.at("config").get<std::string>();
                if (action_name != "configure" && action_name != "build")
                {
                    return std::unexpected(make_invalid_params(
                        "build: `config` applies only to action=\"configure\" or action=\"build\" (the full gate, scoped tests, `all` and webtest "
                        "always run the default configuration)"));
                }
                if (!profile_scan.profile.configurations.contains(requested_config))
                {
                    std::string known;
                    for (const auto& [name, configuration] : profile_scan.profile.configurations)
                    {
                        known += (known.empty() ? "" : ", ") + name;
                    }
                    return std::unexpected(make_invalid_params(
                        "build: `config` \"" + requested_config + "\" is not a configuration of this repo's build profile (" +
                        (known.empty() ? std::string("it declares none -- see `configurations` in .kaarne/build.json") : "known: " + known) + ")"));
                }
            }

            // `webtest` is refused up front (no row) without a
            // webTest block, and takes no ninja targets.
            const bool is_webtest = action_name == "webtest";
            if (is_webtest)
            {
                if (!profile_scan.profile.webTest.has_value() || profile_scan.profile.webTest->command.empty())
                {
                    return std::unexpected(make_invalid_params(
                        "build action=\"webtest\": the build profile of \"" + caller->working_dir +
                        "\" has no `webTest` block with a `command` (add one to .kaarne/build.json: "
                        "{\"webTest\": {\"command\": \"node --test ...\", \"paths\": [\"web/\"], \"timeoutSec\": 300, \"minNodeMajor\": 21}})"));
                }
                if (!targets->empty())
                {
                    return std::unexpected(make_invalid_params("build action=\"webtest\": `targets` does not apply to a web test run"));
                }
                if (arguments.contains("file") && !arguments.at("file").is_null())
                {
                    std::expected<std::string, std::string> checked = std::unexpected(std::string());
                    {
                        UnlockForSlowIo unlocked(deps.dispatch_mutex_held_by_caller, deps.note_dispatch_unlocked_ms, deps.dispatch_holder_for_caller);
                        checked = validate_web_test_file(requested_file, kaarne::path_from_utf8(caller->working_dir), *profile_scan.profile.webTest);
                    }
                    if (!checked)
                    {
                        return std::unexpected(make_invalid_params("build action=\"webtest\": " + checked.error()));
                    }
                    requested_file = *checked;
                }
                if (!requested_file.empty() || !requested_pattern.empty())
                {
                    std::string why;
                    if (web_test_partial_argv(profile_scan.profile.webTest->command, why).empty())
                    {
                        return std::unexpected(make_invalid_params("build action=\"webtest\": " + why));
                    }
                }
            }
            // The scoped test tier: no user `targets`
            // (the row's targets_json carries the scope), a plain `test`
            // never takes a "scope=" target (so the encoding stays
            // unambiguous), and the profile must split its gate into phases
            // (the scoped job reuses gate.concurrentArgs / exclusiveArgs).
            std::string lane_base; // `base` resolved to a full lowercase sha ("" = none)
            if (action_name == "test")
            {
                if (test_scope != TestScope::Kind::Full && !targets->empty())
                {
                    return std::unexpected(make_invalid_params("build action=\"test\" scope=\"" + std::string(TestScope::to_string(test_scope)) +
                        "\": `targets` does not apply to a scoped test run"));
                }
                if (test_scope == TestScope::Kind::Full)
                {
                    for (const auto& target : *targets)
                    {
                        if (target.starts_with(TestScope::kTargetPrefix))
                        {
                            return std::unexpected(make_invalid_params("build action=\"test\": target \"" + target +
                                "\" is reserved (it encodes a scope) -- pass `scope` instead"));
                        }
                    }
                }
                if (test_scope != TestScope::Kind::Full && (!profile_scan.profile.gate.has_value() || !profile_scan.profile.gate->phased()))
                {
                    return std::unexpected(make_invalid_params("build action=\"test\" scope=\"" + std::string(TestScope::to_string(test_scope)) +
                        "\": the build profile of \"" + caller->working_dir +
                        "\" has no phased gate (.kaarne/build.json gate.phases with concurrentArgs and exclusiveArgs) -- a scoped run reuses them"));
                }
                if (!requested_base.empty())
                {
                    // A resolvable commit in THIS worktree, or no row at all.
                    std::expected<std::string, Error> resolved = std::unexpected(Error{.code = 0, .message = ""});
                    {
                        UnlockForSlowIo unlocked(deps.dispatch_mutex_held_by_caller, deps.note_dispatch_unlocked_ms, deps.dispatch_holder_for_caller);
                        resolved = Orchestrator::resolve_commit(working_path, requested_base + "^{commit}");
                    }
                    if (!resolved || !Storage::is_full_commit_sha(*resolved))
                    {
                        return std::unexpected(make_invalid_params("build action=\"test\" scope=\"" + std::string(TestScope::to_string(test_scope)) +
                            "\": `base` \"" + requested_base + "\" is not a commit this worktree (\"" + caller->working_dir +
                            "\") can resolve -- pass the lane tip's sha (or a ref the worktree knows)"));
                    }
                    lane_base = lowercase_ascii(*resolved);
                }
                // Area scope: the list must exist where it will be read (at the
                // base when one is given, else in the working tree), the reader
                // must take it, and it must name the area. The run re-reads it
                // (read_area_list) and re-checks; this is the early answer.
                if (test_scope == TestScope::Kind::Area)
                {
                    TestScope::AreaListRead list;
                    {
                        UnlockForSlowIo unlocked(deps.dispatch_mutex_held_by_caller, deps.note_dispatch_unlocked_ms, deps.dispatch_holder_for_caller);
                        list = TestScope::read_area_list(working_path, lane_base);
                    }
                    if (!list.areas.has_value())
                    {
                        return std::unexpected(make_invalid_params("build action=\"test\", area scope: " + list.message));
                    }
                    if (!TestScope::area_list_has(*list.areas, requested_area))
                    {
                        return std::unexpected(make_invalid_params("build action=\"test\", area scope: " + TestScope::unknown_area_text(*list.areas, requested_area) +
                            " (read at " + list.source + ")"));
                    }
                }
            }

            // The job's test storage
            // backend: a snapshot of the calling session's debug override
            // test_storage (the `debug` tool, debug builds only), read ONCE,
            // here, when the job is created. Every step's ENV RULE
            // environment (build_job_environment) is built from it. It applies
            // to every job that environment covers -- configure, build, test
            // (full, quick, touched) and all -- and not to webtest, which runs
            // node with a bare env and has no storage backend.
            // Debug::live_override erases the override of a session that
            // ended (or whose id now belongs to a resumed run). No override,
            // or a release build where this lookup is compiled out, gives the
            // default sqlite Selection: the legacy row, log, summary and
            // verdict. An active override must be enabled by the repo's
            // profile (`storageBackends`). postgres also needs the owner's
            // instance setting test_pg_root, read for THIS job (no restart
            // after an edit) and checked for its binaries. Every refusal
            // names why and writes no row.
            BuildStorage::Selection storage_selection;
#if KAARNE_ENABLE_DEBUG_TOOLS
            if (action_name != "webtest" && deps.debug_overrides != nullptr && !caller->session_id.empty())
            {
                auto value = Debug::live_override(deps.db, *deps.debug_overrides, caller->session_id, Debug::kTestStorageKey);
                if (!value)
                {
                    return std::unexpected(make_internal_error("build: could not read the calling session's debug override: " + value.error().message));
                }
                if (value->has_value())
                {
                    if (const auto selected = BuildStorage::selection_from_override(**value))
                    {
                        storage_selection = *selected;
                    }
                }
            }
            if (BuildStorage::records_provenance(storage_selection))
            {
                if (auto refusal = BuildStorage::profile_refusal(profile_scan.profile.storageBackends, storage_selection.backend))
                {
                    return std::unexpected(make_invalid_params(*refusal));
                }
                if (storage_selection.postgres())
                {
                    std::expected<std::string, Error> root = std::string{};
                    std::optional<std::string> root_refusal;
                    {
                        UnlockForSlowIo unlocked(deps.dispatch_mutex_held_by_caller, deps.note_dispatch_unlocked_ms, deps.dispatch_holder_for_caller);
                        root = deps.write_queue.submit([](Storage::Database& db) { return Storage::get_instance_test_pg_root(db); }).get();
                        if (root)
                        {
                            root_refusal = BuildStorage::pg_root_refusal(*root);
                        }
                    }
                    if (!root)
                    {
                        return std::unexpected(make_internal_error("build: could not read the instance setting test_pg_root: " + root.error().message));
                    }
                    if (root_refusal)
                    {
                        return std::unexpected(make_invalid_params(*root_refusal));
                    }
                    storage_selection.pg_root = *root;
                }
            }
#endif // KAARNE_ENABLE_DEBUG_TOOLS

            // scope="browser" needs the profile's browser block
            // (refused up front, no row); `repeat` is clamped to 1..maxRepeat
            // (a maxRepeat below 1 counts as 1) and recorded on the row.
            WebTestScope web_scope;
            if (browser_scope)
            {
                const auto& browser_block = profile_scan.profile.webTest->browser;
                if (!browser_block.has_value() || browser_block->command.empty())
                {
                    return std::unexpected(make_invalid_params(
                        "build action=\"webtest\" scope=\"browser\": the build profile of \"" + caller->working_dir +
                        "\" has no `webTest.browser` block with a `command` (add one to .kaarne/build.json: "
                        "{\"webTest\": {..., \"browser\": {\"command\": \"node --test \\\"web/browser/**/*.browser.mjs\\\"\", "
                        "\"timeoutSec\": 600, \"maxRepeat\": 10}}})"));
                }
                web_scope.browser = true;
                web_scope.all = requested_all;
                if (requested_repeat.has_value())
                {
                    web_scope.repeat = std::clamp(*requested_repeat, 1, std::max(1, browser_block->maxRepeat));
                }
            }
            else
            {
                web_scope.file = requested_file; // "" unless a partial run was asked for
                web_scope.pattern = requested_pattern;
            }

            // head_sha: worktree HEAD at spawn, a real `git`
            // subprocess — released around, same as every other git call
            // this codebase's tool handlers make (ToolsGit.cpp's own
            // worktree_create). Best-effort: an unresolvable HEAD (a bare/
            // corrupt checkout) leaves this "" rather than failing the
            // whole build call — its consumer (a Verifier citing this
            // job by id) simply can't use head_sha-matching for that job,
            // which is an honest degrade, not a crash.
            std::string head_sha;
            // The gate dir is resolved ONCE, here (env >
            // config.json > build_root()/.gate-lock; a config.json read, so
            // with dispatch_mutex_ released alongside the git call), and
            // carried on the spawn context so a job that waits in the queue
            // never re-resolves it against a changed environment.
            std::filesystem::path gate_lock_dir;
            std::filesystem::path web_slot_gate_dir;
            std::optional<std::string> old_preset_refusal;
            {
                UnlockForSlowIo unlocked(deps.dispatch_mutex_held_by_caller, deps.note_dispatch_unlocked_ms, deps.dispatch_holder_for_caller);
                if (auto sha = Orchestrator::resolve_commit(working_path, "HEAD"); sha)
                {
                    head_sha = *sha;
                }
                // A configure -- configure, build and all run one -- in a
                // checkout whose profile names the preset family under its old name would fail with cmake's "no such
                // preset" (this build writes the new family only). One file read, so outside dispatch_mutex_.
                if (action_name == "configure" || action_name == "build" || action_name == "all")
                {
                    old_preset_refusal = Orchestrator::refuse_checkout_with_old_preset(working_path);
                }
                if (build_job_takes_gate_lock(action_name, ""))
                {
                    gate_lock_dir = Orchestrator::resolve_gate_lock_dir().value;
                    web_slot_gate_dir = gate_lock_dir;
                }
                else if (action_name == "webtest")
                {
                    web_slot_gate_dir = Orchestrator::resolve_gate_lock_dir().value; // The web slots only, no lock
                }
            }
            if (old_preset_refusal)
            {
                return std::unexpected(make_invalid_params("build action=\"" + std::string(action_name) + "\": refused: " + *old_preset_refusal));
            }

            const std::filesystem::path launcher_path = working_path / Platform::build_launcher_file_name(); // .bat (cmd.exe) | .sh (/bin/sh)

            std::error_code exists_ec;
            // A web test run needs neither the launcher nor the
            // build junction (it never touches either).
            if (!is_webtest && (!std::filesystem::exists(launcher_path, exists_ec) || exists_ec))
            {
                UnlockForSlowIo unlocked(deps.dispatch_mutex_held_by_caller, deps.note_dispatch_unlocked_ms, deps.dispatch_holder_for_caller);
                // Self-heal (a worktree provisioned before any
                // launcher existed, and a worktree a
                // daemon of an older build provisioned, holding only the
                // old-named launcher pair: the presets are rewritten with
                // this build's family (the new one only), the
                // kaarne-build pair is written and a marked old pair is
                // removed, all before the job's canary baseline,
                // so nothing launches the old file): provision_worktree
                // (Worktree.hpp) is the one currently-exposed entry point
                // whose own manifest pass re-runs the writers
                // (write_cmake_user_presets/write_build_launchers,
                // Worktree.cpp — both file-local, no narrower exposed
                // writer exists today). repo_root == working_path here
                // deliberately: every OTHER manifest step degrades to
                // "already present, skip" or "no generator, honestly
                // skip" against that self-referential repo_root, and the
                // launcher pair's own generated content depends only on
                // working_path's resolved BuildProfile, never on
                // repo_root's identity (see write_build_launchers' own
                // call site inside provision_worktree).
                auto provisioned = Orchestrator::provision_worktree(working_path, working_path);
                if (!provisioned)
                {
                    return std::unexpected(make_internal_error(
                        "build action=\"" + std::string(action_name) + "\": kaarne-build.bat/.sh missing under \"" + caller->working_dir +
                        "\" and self-heal provisioning failed: " + provisioned.error().message));
                }
                if (!std::filesystem::exists(launcher_path, exists_ec) || exists_ec)
                {
                    return std::unexpected(make_internal_error(
                        "build action=\"" + std::string(action_name) + "\": kaarne-build.bat/.sh still missing under \"" + caller->working_dir +
                        "\" after self-heal provisioning — is this a real git checkout?"));
                }
            }

            // heal a missing (or
            // dangling) `<worktree>/build` junction BEFORE the job row exists.
            // The generated kaarne-build.bat builds into the CENTRAL path but
            // runs the test step from `.\build\kaarne_tests.exe`, so a lost
            // junction would fail the job with only "The system cannot find
            // the path specified" (exit 3, no doctest output). So: heal it (mklink /J to the central dir, logged);
            // only if healing fails, refuse with an error that names both
            // `<wt>\build` and the central target. No-op for the primary
            // checkout / anything outside the worktrees root.
            if (!is_webtest)
            {
                UnlockForSlowIo unlocked(deps.dispatch_mutex_held_by_caller, deps.note_dispatch_unlocked_ms, deps.dispatch_holder_for_caller);
                const auto heal = Orchestrator::ensure_worktree_build_link_if_provisioned(working_path);
                if (heal.status == Orchestrator::BuildLinkHealStatus::Healed)
                {
                    std::cerr << "Kaarne: build action=\"" << action_name << "\" healed missing build junction "
                              << kaarne::utf8_string(heal.link_path) << " -> " << kaarne::utf8_string(heal.central_target) << '\n';
                }
                else if (heal.status == Orchestrator::BuildLinkHealStatus::Failed)
                {
                    return std::unexpected(make_internal_error(
                        "build action=\"" + std::string(action_name) + "\": " + heal.error + " (worktree build junction "
                        + kaarne::utf8_string(heal.link_path) + " is missing; central target " + kaarne::utf8_string(heal.central_target)
                        + ") -- recreate it with `cmd /c mklink /J <worktree>\\build <central target>`"));
                }
            }

            std::string targets_json;
            if (!targets->empty())
            {
                nlohmann::json targets_array = nlohmann::json::array();
                for (const auto& target : *targets)
                {
                    targets_array.push_back(target);
                }
                targets_json = targets_array.dump();
            }
            else if (web_scope.browser)
            {
                // See kWebScopeBrowserTarget: the scope lives on the row (no
                // schema change) so status/cancel/restart derive the same key.
                nlohmann::json scope_array = nlohmann::json::array({std::string(kWebScopeBrowserTarget)});
                if (web_scope.repeat.has_value())
                {
                    scope_array.push_back(std::string(kWebRepeatTargetPrefix) + std::to_string(*web_scope.repeat));
                }
                if (web_scope.all)
                {
                    scope_array.push_back(std::string(kWebAllTarget));
                }
                targets_json = scope_array.dump();
            }
            else if (web_scope.partial())
            {
                // The partial scope on the row (no schema change); restart / status read it back.
                nlohmann::json scope_array = nlohmann::json::array();
                if (!web_scope.file.empty())
                {
                    scope_array.push_back(std::string(kWebFileTargetPrefix) + web_scope.file);
                }
                if (!web_scope.pattern.empty())
                {
                    scope_array.push_back(std::string(kWebPatternTargetPrefix) + web_scope.pattern);
                }
                targets_json = scope_array.dump();
            }
            else if (test_scope != TestScope::Kind::Full)
            {
                // The scope on the row, no schema change.
                nlohmann::json scope_array = nlohmann::json::array({TestScope::target_for(test_scope)});
                if (test_scope == TestScope::Kind::Area)
                {
                    // The scope target, then "area=<id>","depth=<d>"(,"base=<sha>"): the whole encoding is TestScope::area_targets.
                    scope_array = nlohmann::json(TestScope::area_targets(requested_area, area_depth, lane_base));
                }
                else if (test_scope == TestScope::Kind::Cases)
                {
                    scope_array.push_back(TestScope::cases_target_for(requested_cases));
                    if (cases_repeat != 1)
                    {
                        scope_array.push_back(TestScope::cases_repeat_target_for(cases_repeat));
                    }
                }
                if (!lane_base.empty() && test_scope != TestScope::Kind::Area) // area_targets already carries it
                {
                    scope_array.push_back(TestScope::base_target_for(lane_base));
                }
                targets_json = scope_array.dump();
            }

            // The named configuration, recorded on the row like
            // "storage=" below (no schema change): "config=<name>".
            if (!requested_config.empty())
            {
                nlohmann::json with_config = targets_json.empty()
                    ? nlohmann::json::array()
                    : nlohmann::json::parse(targets_json, /*cb=*/nullptr, /*allow_exceptions=*/false);
                if (!with_config.is_array())
                {
                    with_config = nlohmann::json::array();
                }
                with_config.push_back(std::string(kBuildConfigTargetPrefix) + requested_config);
                targets_json = with_config.dump();
            }

            // An active override is recorded on the row (no
            // schema change): "storage=<backend>" after any other entry. The
            // spawn context's ninja `targets` never carry it.
            if (BuildStorage::records_provenance(storage_selection))
            {
                nlohmann::json with_storage = targets_json.empty()
                    ? nlohmann::json::array()
                    : nlohmann::json::parse(targets_json, /*cb=*/nullptr, /*allow_exceptions=*/false);
                if (!with_storage.is_array())
                {
                    with_storage = nlohmann::json::array();
                }
                with_storage.push_back(BuildStorage::target_for(storage_selection.backend));
                targets_json = with_storage.dump();
            }

            Storage::BuildJobDraft draft{
                .session_id = caller->session_id,
                .origin_kind = caller->origin_kind,
                .origin_id = caller->origin_id,
                .repo_id = caller->repo_id,
                .working_dir = caller->working_dir,
                .runner = "local",
                .action = std::string(action_name),
                .system = system_str,
                .targets_json = targets_json,
                .head_sha = head_sha,
            };

            std::expected<std::string, Error> job_id;
            {
                UnlockForSlowIo unlocked(deps.dispatch_mutex_held_by_caller, deps.note_dispatch_unlocked_ms, deps.dispatch_holder_for_caller);
                job_id = deps.write_queue.submit([&](Storage::Database& db) { return Storage::create_build_job(db, draft); }).get();
            }
            if (!job_id)
            {
                return std::unexpected(make_internal_error(job_id.error().message));
            }

            // BINARY CHECK -- a `test` job (every scope runs
            // the test binary) whose worktree has no test binary fails HERE,
            // before it takes a scheduler slot, a gate ticket, a slot or the
            // lock: queued behind a busy gate for an hour only to fail with
            // "The system cannot find the path specified" helped nobody. Only
            // a repo-relative test binary of this product counts (the
            // profile's own file only -- no old-named twin is built or
            // run any more); any other test line (ctest, cargo, a stand-in)
            // is never checked.
            if (action_name == "test")
            {
                std::optional<std::string> missing_binary;
                {
                    UnlockForSlowIo unlocked(deps.dispatch_mutex_held_by_caller, deps.note_dispatch_unlocked_ms, deps.dispatch_holder_for_caller);
                    const std::string& test_line = profile_scan.profile.test;
                    const std::string program = test_line.substr(0, test_line.find_first_of(" \t"));
                    const std::filesystem::path program_path = kaarne::path_from_utf8(program);
                    if (!program.empty() && program_path.is_relative() && kaarne::is_test_binary_name(program))
                    {
                        std::error_code ec;
                        if (!std::filesystem::is_regular_file(working_path / program_path, ec))
                        {
                            missing_binary = kaarne::utf8_string(working_path / program_path);
                        }
                    }
                }
                if (missing_binary)
                {
                    UnlockForSlowIo unlocked(deps.dispatch_mutex_held_by_caller, deps.note_dispatch_unlocked_ms, deps.dispatch_holder_for_caller);
                    const std::string why = "the test binary " + *missing_binary +
                        " does not exist in this worktree's build dir -- build first (`build action=build`), then run the test job";
                    std::cerr << "Kaarne: build job " << *job_id << " (test) failed before queueing: " << why << std::endl;
                    std::error_code dir_ec;
                    const std::filesystem::path log_dir = build_job_log_dir(working_path);
                    std::filesystem::create_directories(log_dir, dir_ec);
                    const std::filesystem::path log_path = log_dir / kaarne::path_from_utf8(*job_id + ".log");
                    const std::string log_path_str = kaarne::utf8_string(log_path);
                    {
                        std::ofstream log(log_path, std::ios::trunc | std::ios::binary);
                        log << "Kaarne: test test-binary-missing: " << why << "\n";
                    }
                    const nlohmann::json summary{
                        {"tail", nlohmann::json::array({"Kaarne: test test-binary-missing: " + why})},
                        {"reason", "test-binary-missing"},
                        {"testBinary", *missing_binary},
                    };
                    const auto started = deps.write_queue.submit([&](Storage::Database& db) {
                        return Storage::start_build_job_running(db, *job_id, std::nullopt, std::string{}, log_path_str);
                    }).get();
                    // A row a canceller closed meanwhile keeps its status.
                    if (!started.has_value() || *started)
                    {
                        (void)deps.write_queue.submit([&](Storage::Database& db) {
                            return Storage::finish_build_job(db, *job_id, "failed", std::nullopt, row_summary_dump(summary));
                        }).get();
                    }
                }
                if (missing_binary)
                {
                    return wait_for_build_job(deps, *job_id, wait_seconds, *until, *include_tail);
                }
            }

            // "the queue IS the lock": job_class/scheduler_key are fixed
            // right here, at row-creation time, from the SAME action_name/
            // caller fields the row itself was just built from — never
            // recomputed later from something that could have drifted.
            const Orchestrator::BuildJobClass job_class = job_class_for_action(action_name);
            const std::string scheduler_key = scheduler_key_for_job(caller->repo_id, caller->working_dir, web_scope, test_scope, action_name);

            BuildJobSpawnContext spawn_ctx{
                .job_id = *job_id,
                .working_dir = working_path,
                .launcher_path = launcher_path,
                .action = std::string(action_name),
                .targets = *targets,
                .origin_kind = caller->origin_kind,
                .origin_id = caller->origin_id,
                .job_class = job_class,
                .scheduler_key = scheduler_key,
                .session_id = caller->session_id,
                .repo_id = caller->repo_id,
                .system = system_str,
                .head_sha = head_sha,
            };
            spawn_ctx.notify = BuildJobNotifyTarget{.route = mailbox_route_for(deps, caller->session_id), .enabled = *notify};
            spawn_ctx.gate_lock_dir = gate_lock_dir;
            spawn_ctx.web_slot_gate_dir = web_slot_gate_dir;
            // The gate policy and the
            // resolved test command are only ever needed (and only ever
            // carried onto the spawn context) for a top-level `test` job —
            // every rerun this job's own verdict chain spawns later reuses
            // `ctx.resolved_test_command` directly, never re-resolving
            // BuildProfile a second time.
            if (action_name == "test" && profile_scan.profile.gate.has_value())
            {
                spawn_ctx.gate = profile_scan.profile.gate;
                spawn_ctx.resolved_test_command = profile_scan.profile.test;
            }
            // GATE-WEB-PHASE: a top-level `test`/`all` carries the
            // webTest block too -- its gate runs the web suite first.
            if (is_webtest || ((action_name == "test" || action_name == "all") && profile_scan.profile.webTest.has_value() &&
                                  !profile_scan.profile.webTest->command.empty()))
            {
                spawn_ctx.web_test = profile_scan.profile.webTest;
                spawn_ctx.web_test_env.assign(profile_scan.profile.env.begin(), profile_scan.profile.env.end());
            }
            // The conditional desktop phase rides on test/all too.
            if ((action_name == "test" || action_name == "all") && profile_scan.profile.desktopTest.has_value() &&
                !profile_scan.profile.desktopTest->paths.empty())
            {
                spawn_ctx.desktop_test = profile_scan.profile.desktopTest;
            }
            if (wants_desktop_target)
            {
                spawn_ctx.desktop_step = BuildDesktopStep::Target;
            }
            else if (action_name == "all" && profile_scan.profile.desktop.has_value() && profile_scan.profile.desktop->inAll)
            {
                spawn_ctx.desktop_step = BuildDesktopStep::AfterAll;
            }
            spawn_ctx.web_scope = web_scope;
            spawn_ctx.test_scope = test_scope;
            spawn_ctx.lane_base = lane_base;
            spawn_ctx.cases = requested_cases;
            spawn_ctx.cases_repeat = cases_repeat;
            spawn_ctx.area_id = requested_area;
            spawn_ctx.area_depth = area_depth;
            spawn_ctx.storage = storage_selection;
            spawn_ctx.build_config = requested_config;

            // test_concurrency/build_concurrency (RootsConfig.hpp) —
            // resolved fresh right here (env > config.json > default),
            // never cached, so an operator's `--set-test-concurrency`/
            // `--set-build-concurrency` takes effect for the very next
            // scheduling decision without a daemon restart.
            const int capacity = capacity_for_job(job_class, web_scope, test_scope);

            // Whether this job starts NOW (a free slot) or later
            // (BuildJobScheduler::release_slot hands it its own std::
            // jthread once one frees up), this handler itself never blocks
            // on the subprocess — it returns as soon as the row is
            // inserted (or after `wait` below). The thread
            // is handed to BuildJobRegistry::track_thread instead of being
            // `.detach()`ed — Server::~Server() joins it (after cancelling
            // it, BuildJobRegistry::cancel_all()) before the WriteQueue
            // this closure captures a raw pointer to is destroyed. See
            // BuildJobRegistry.hpp's own header comment for the full
            // reasoning; this file's own top-of-file comment (just above
            // the namespace) records the gap this closes.
            Orchestrator::BuildJobScheduler::QueuedEntry entry{
                .job_id = *job_id,
                .start =
                    [write_queue = &deps.write_queue, spawn_ctx]() mutable {
                        Orchestrator::BuildJobRegistry::instance().track_thread(
                            std::jthread(run_build_job_in_background, write_queue, std::move(spawn_ctx)));
                    },
            };
            (void)Orchestrator::BuildJobScheduler::instance().try_start_or_enqueue(job_class, scheduler_key, std::move(entry), capacity);

            return wait_for_build_job(deps, *job_id, wait_seconds, *until, *include_tail);
        }

        // `build action="status"` with NO `jobId`: the
        // machine-wide state BUILD ETIQUETTE itself consults, so a caller
        // can check before even submitting a run instead of only
        // discovering a queueReason after the fact. Sourced from the SAME
        // state the unified gate and the etiquette
        // checks already track -- Orchestrator::enumerate_machine_processes
        // (the process tracker), resolve_gate_lock_dir/
        // read_gate_lock_owner/parse_gate_lock_owner_pid
        // and BuildJobRegistry::map_test_process_pids_to_job_ids
        // -- never a second, divergent lock-state mechanism.
        // ONE Toolhelp snapshot serves ninja/kaarneTests/gateLock.pidAlive
        // together, released around dispatch_mutex_ the same way every
        // other OS/DB call in this file already is.
        // The machine facts as data -- `structured` is the
        // `{machine: {...}}` object both this tool's status response and
        // GET /api/build-machine serve (one implementation), `text` the tool's
        // own one-line summary.
        struct MachineStatusParts
        {
            nlohmann::json structured;
            std::string text;
        };

        [[nodiscard]] MachineStatusParts build_machine_status_parts(ToolDeps& deps)
        {
            UnlockForSlowIo unlocked(deps.dispatch_mutex_held_by_caller, deps.note_dispatch_unlocked_ms, deps.dispatch_holder_for_caller);

            const auto processes = etiquette_machine_processes(); // the run actions' own census (test seam or the real Toolhelp snapshot)
            // Same needles/self-exclusion as check_build_etiquette's own
            // count_running_ninja_processes/find_running_test_process_pid
            // (both just above) -- this is the SAME state a run action's
            // own etiquette check consults, never a second, divergent
            // count. Self-exclusion matters for the identical reason: this
            // codebase's own test suite runs AS kaarne_tests.exe, so without
            // it every doctest case would see itself in `kaarneTests[]`.
            const std::string ninja_needle = Orchestrator::image_rule_key(ninja_process_image_name());
            const std::string test_image_needle = Orchestrator::image_rule_key(Orchestrator::gate_lock_test_image_name());
            const long long self_pid = Orchestrator::current_process_pid();
            int ninja_count = 0;
            std::vector<Orchestrator::TrackedProcess> test_processes;
            for (const auto& process : processes)
            {
                if (process.pid == self_pid)
                {
                    continue;
                }
                const std::string key = Orchestrator::image_rule_key(process.image);
                if (key == ninja_needle)
                {
                    ++ninja_count;
                }
                else if (key == test_image_needle)
                {
                    test_processes.push_back(process);
                }
            }

            const auto pid_to_job_id =
                Orchestrator::BuildJobRegistry::instance().map_test_process_pids_to_job_ids(Orchestrator::gate_lock_test_image_name());
            std::vector<std::string> job_ids_to_resolve;
            for (const auto& process : test_processes)
            {
                if (auto it = pid_to_job_id.find(process.pid); it != pid_to_job_id.end())
                {
                    job_ids_to_resolve.push_back(it->second);
                }
            }
            std::unordered_map<std::string, std::string> job_session_ids;
            if (!job_ids_to_resolve.empty())
            {
                // Every write_queue.submit() callable must return
                // std::expected<T, Error> -- retry_on_busy (Retry.hpp)
                // inspects .has_value()/.error() on whatever `fn` returns
                // to decide whether a SQLITE_BUSY retry applies. This is a
                // pure read against rows this same call already knows
                // exist, so there is no real failure mode to report --
                // Error{} is never actually produced, just the shape
                // retry_on_busy requires.
                auto resolved =
                    deps.write_queue
                        .submit([&](Storage::Database& db) -> std::expected<std::unordered_map<std::string, std::string>, Error> {
                            std::unordered_map<std::string, std::string> out;
                            for (const auto& id : job_ids_to_resolve)
                            {
                                auto row = Storage::get_build_job(db, id);
                                if (row && row->has_value())
                                {
                                    out[id] = (*row)->session_id;
                                }
                            }
                            return out;
                        })
                        .get();
                if (resolved)
                {
                    job_session_ids = std::move(*resolved);
                }
            }

            nlohmann::json kaarne_tests = nlohmann::json::array();
            for (const auto& process : test_processes)
            {
                nlohmann::json entry{
                    {"pid", process.pid},
                    {"startedAt", Orchestrator::format_process_start_time(process.start_time)},
                    {"sessionId", nullptr},
                };
                if (auto job_it = pid_to_job_id.find(process.pid); job_it != pid_to_job_id.end())
                {
                    if (auto session_it = job_session_ids.find(job_it->second);
                        session_it != job_session_ids.end() && !session_it->second.empty())
                    {
                        entry["sessionId"] = session_it->second;
                    }
                }
                kaarne_tests.push_back(std::move(entry));
            }

            const std::filesystem::path gate_dir = Orchestrator::resolve_gate_lock_dir().value;
            std::error_code gate_exists_ec;
            const bool gate_held = std::filesystem::exists(gate_dir, gate_exists_ec) && !gate_exists_ec;
            // `ownerState` (ok|unparseable|missing|unreadable
            // while held, else null) and `lastReclaim` ({at, message,
            // reportedTo} from <gate dir>.last-reclaim, whichever process
            // reclaimed; null when none was ever recorded).
            nlohmann::json gate_lock_json{
                {"held", gate_held}, {"owner", nullptr}, {"ownerState", nullptr}, {"ageSec", nullptr}, {"pidAlive", nullptr}, {"lastReclaim", nullptr}};
            if (const auto reclaim_record = Orchestrator::read_gate_lock_reclaim_record(gate_dir))
            {
                gate_lock_json["lastReclaim"] = nlohmann::json{{"at", reclaim_record->at},
                    {"message", sanitize_utf8_lossy(reclaim_record->message)},
                    {"reportedTo", reclaim_record->reported_to.empty() ? nlohmann::json(nullptr) : nlohmann::json(reclaim_record->reported_to)}};
            }
            if (gate_held)
            {
                std::error_code owner_exists_ec;
                const bool owner_file_exists =
                    std::filesystem::exists(gate_dir / std::string(Orchestrator::kGateLockOwnerFileName), owner_exists_ec) || owner_exists_ec;
                gate_lock_json["ownerState"] = owner_file_exists ? "unreadable" : "missing";
                if (auto owner = Orchestrator::read_gate_lock_owner(gate_dir))
                {
                    // "<unparseable, N bytes>", never raw NULs.
                    gate_lock_json["owner"] = sanitize_utf8_lossy(Orchestrator::gate_lock_owner_display(*owner));
                    gate_lock_json["ownerState"] = Orchestrator::gate_lock_owner_parses(*owner) ? "ok" : "unparseable";
                    // The RESOLVED pid (winpid= when the
                    // owner supplies one) first; a bare manual pid=$$ is an
                    // MSYS pid, so without winpid= this stays a best-effort
                    // raw-pid probe (false for a live Git Bash holder).
                    auto owner_pid = Orchestrator::resolve_gate_lock_owner_os_pid(*owner);
                    if (!owner_pid)
                    {
                        owner_pid = Orchestrator::parse_gate_lock_owner_pid(*owner);
                    }
                    if (owner_pid)
                    {
                        // Judged on the owner pid itself
                        // (OpenProcess + wait), not on membership in the
                        // machine snapshot taken above.
                        gate_lock_json["pidAlive"] = Orchestrator::os_process_is_alive(*owner_pid);
                    }
                }
                std::error_code mtime_ec;
                // A dir with no owner.txt: the dir's own age.
                const auto owner_mtime = std::filesystem::last_write_time(
                    owner_file_exists ? gate_dir / std::string(Orchestrator::kGateLockOwnerFileName) : gate_dir, mtime_ec);
                if (!mtime_ec)
                {
                    const auto age_sec =
                        std::chrono::duration_cast<std::chrono::seconds>(std::filesystem::file_time_type::clock::now() - owner_mtime).count();
                    gate_lock_json["ageSec"] = static_cast<long long>(age_sec);
                }
            }

            // ONE
            // round trip for both row lists AND every distinct action+
            // repo_id pair's own history-based estimate (see QueueEtaSnapshot's
            // own comment above).
            // build action=status is polled
            // every ~20 s, and this read -- an unindexed ORDER BY queued_at over
            // build_job (list_build_jobs), plus one status-index scan + sort per
            // distinct action+repo pair (median_build_job_duration_sec) -- held the
            // single writer thread 1.0-1.6 s each time (a `sqlite-write-hold`
            // log label). It now runs on
            // Server::snapshot_reader_, the route GET /api/build-jobs and the board
            // poll take; the write-queue job stays as the fallback for a reader that
            // refuses (in-memory db, Postgres, replaced file, shutdown) and for a
            // handler built without a Server (deps.snapshot_reader == nullptr).
            std::optional<std::expected<QueueEtaSnapshot, Error>> snapshot_read;
            if (deps.snapshot_reader != nullptr)
            {
                auto on_reader = deps.snapshot_reader->read([](Storage::Database& db) { return read_queue_eta_snapshot_on(db); }, {});
                if (on_reader)
                {
                    snapshot_read.emplace(std::move(*on_reader));
                }
            }
            if (!snapshot_read)
            {
                snapshot_read.emplace(
                    deps.write_queue.submit([](Storage::Database& db) { return read_queue_eta_snapshot_on(db); }).get());
            }
            auto snapshot = std::move(*snapshot_read);

            nlohmann::json queued = nlohmann::json::array();
            const auto gate_tickets = read_live_gate_tickets();
            std::unordered_set<std::string> ticketed_job_ids;
            std::vector<nlohmann::json> gate_entries;
            std::vector<nlohmann::json> other_entries;
            if (snapshot)
            {
                // Per-job etaSec: the original
                // wording, "sum of running/queued jobs' median durations
                // from build_job history" -- restricted to the jobs that
                // actually block THIS one: every row still 'running' in the
                // SAME (class, repo) scheduler bucket (it must finish
                // before this bucket's slot frees at all), plus every OTHER
                // queued row in that same bucket strictly ahead of it in
                // the in-memory FIFO (queue_position -- BuildJobScheduler.
                // hpp: 1-based, 0 = not currently tracked by this process's
                // own FIFO, e.g. a restart-survivor not yet re-enqueued).
                for (const auto& row : snapshot->queued)
                {
                    const auto job_class = job_class_for_action(row.action);
                    const std::string scheduler_key = scheduler_key_for_row(row);
                    const int queue_position =
                        Orchestrator::BuildJobScheduler::instance().queue_position(job_class, scheduler_key, row.job_id);
                    const auto reason = build_job_queue_reason(row, queue_position);

                    double row_eta_sec = 0.0;
                    for (const auto& running_row : snapshot->running)
                    {
                        if (job_class_for_action(running_row.action) == job_class &&
                            scheduler_key_for_row(running_row) == scheduler_key)
                        {
                            row_eta_sec += snapshot->estimate_sec.at(eta_history_key(running_row.action, running_row.repo_id));
                        }
                    }
                    if (queue_position > 0)
                    {
                        for (const auto& other_row : snapshot->queued)
                        {
                            if (other_row.job_id == row.job_id)
                            {
                                continue;
                            }
                            if (job_class_for_action(other_row.action) != job_class ||
                                scheduler_key_for_row(other_row) != scheduler_key)
                            {
                                continue;
                            }
                            const int other_position =
                                Orchestrator::BuildJobScheduler::instance().queue_position(job_class, scheduler_key, other_row.job_id);
                            if (other_position > 0 && other_position < queue_position)
                            {
                                row_eta_sec += snapshot->estimate_sec.at(eta_history_key(other_row.action, other_row.repo_id));
                            }
                        }
                    }

                    // A phased test job still waiting for its
                    // CONCURRENT phase (this process knows) needs no gate lock
                    // yet: it is not a gate-queue entry.
                    const auto phase_state = Orchestrator::BuildJobRegistry::instance().job_phase(row.job_id);
                    const bool concurrent_waiter = phase_state.has_value() && phase_state->current == "concurrent-queued";
                    // A top-level test|all row's
                    // queuePosition is its MACHINE-WIDE gate position.
                    const bool gate_row = row_takes_gate_lock(row) && !concurrent_waiter;
                    // A concurrent waiter holds a READER ticket (full
                    // gate or scoped quick step) -- recorded on its own entry, so
                    // the ticket loop below does not list the job a second time.
                    const int ticket_index = (gate_row || concurrent_waiter) ? find_job_gate_ticket(gate_tickets, row.job_id) : -1;
                    const int position = gate_row ? machine_gate_position(row, queue_position, gate_tickets) : queue_position;
                    if (ticket_index >= 0)
                    {
                        ticketed_job_ids.insert(row.job_id);
                    }
                    nlohmann::json entry{
                        {"jobId", row.job_id},
                        {"sessionId", row.session_id},
                        {"action", row.action},
                        {"workingDir", row.working_dir},
                        {"queuePosition", position},
                        {"slotPosition", queue_position},
                        {"queueReason", reason ? nlohmann::json(*reason) : nlohmann::json(nullptr)},
                        {"etaSec", static_cast<int>(row_eta_sec + 0.5)},
                        {"gate", gate_row},
                        {"ticket", ticket_index >= 0 ? nlohmann::json(gate_tickets[static_cast<std::size_t>(ticket_index)].key) : nlohmann::json(nullptr)},
                        {"kind", "daemon"},
                        {"owner", ticket_index >= 0 ? nlohmann::json(gate_tickets[static_cast<std::size_t>(ticket_index)].owner) : nlohmann::json(nullptr)},
                        {"youAreNext", gate_row && position == 1},
                        {"phase", phase_state ? nlohmann::json(phase_state->current) : nlohmann::json(nullptr)},
                    };
                    (gate_row ? gate_entries : other_entries).push_back(std::move(entry));
                }
            }
            // A lock waiter behind an EXCLUSIVE phase waits for
            // that phase, not for a whole suite: the median exclusive-phase
            // duration of recent phased rows (history fallback otherwise).
            const double exclusive_eta_unit =
                (snapshot && snapshot->exclusive_phase_sec) ? *snapshot->exclusive_phase_sec : kBuildJobEtaFallbackSec;
            // Every live ticket no local queued row accounts for: another
            // kaarne.exe's job whose row this DB does not hold, a bare
            // operator, a manual `kaarne.exe gate take` -- and a
            // RUNNING phased job queued for its exclusive phase.
            for (std::size_t i = 0; i < gate_tickets.size(); ++i)
            {
                const auto& ticket = gate_tickets[i];
                if (ticket.daemon && ticketed_job_ids.contains(ticket.job_id))
                {
                    continue;
                }
                const bool exclusive_phase = ticket.phase == "exclusive";
                const bool reader = is_reader_gate_ticket(ticket);
                const Storage::BuildJobRow* running_row = nullptr;
                if (snapshot && ticket.daemon)
                {
                    for (const auto& row : snapshot->running)
                    {
                        if (row.job_id == ticket.job_id)
                        {
                            running_row = &row;
                        }
                    }
                }
                std::string reason = i == 0 ? std::string("head of the machine-wide gate queue")
                                            : "machine-wide gate queue position " + std::to_string(i + 1) + " of " + std::to_string(gate_tickets.size());
                if (exclusive_phase)
                {
                    reason = "GATE-SLICES: concurrent phase done; waiting for the gate lock to run the EXCLUSIVE phase -- " + reason;
                }
                else if (reader)
                {
                    reason = "GATE-SLICES: waiting to start the CONCURRENT-SAFE phase (no gate lock needed; a FIFO reader yields to the held lock and "
                             "to older tickets only) -- " +
                        reason;
                }
                // Ahead of ticket i: the i older tickets, plus the current
                // holder. Only estimated when every one of them is a phased
                // (exclusive-phase) waiter -- a legacy whole-suite ticket
                // ahead holds the lock for a whole suite, which is unknown.
                nlohmann::json eta = nullptr;
                bool all_exclusive = exclusive_phase;
                for (std::size_t k = 0; k < i && all_exclusive; ++k)
                {
                    all_exclusive = gate_tickets[k].phase == "exclusive";
                }
                if (all_exclusive)
                {
                    eta = static_cast<int>((static_cast<double>(i) + (gate_held ? 1.0 : 0.0)) * exclusive_eta_unit + 0.5);
                }
                gate_entries.push_back(nlohmann::json{
                    {"jobId", ticket.daemon ? nlohmann::json(ticket.job_id) : nlohmann::json(nullptr)},
                    {"sessionId", ticket.daemon && !ticket.session_id.empty() ? nlohmann::json(ticket.session_id) : nlohmann::json(nullptr)},
                    {"action", ticket.action.empty() ? nlohmann::json(nullptr) : nlohmann::json(ticket.action)},
                    {"workingDir", running_row != nullptr ? nlohmann::json(running_row->working_dir) : nlohmann::json(nullptr)},
                    {"queuePosition", static_cast<int>(i) + 1},
                    {"slotPosition", 0},
                    {"queueReason", reason},
                    {"etaSec", eta},
                    {"gate", true},
                    {"ticket", ticket.key},
                    {"kind", ticket.daemon ? "daemon" : "manual"},
                    {"owner", ticket.owner},
                    {"youAreNext", i == 0},
                    {"phase", ticket.phase.empty() ? nlohmann::json(nullptr)
                                                   : nlohmann::json(exclusive_phase ? std::string("exclusive-queued")
                                                                                    : ticket.phase == "concurrent" ? std::string("concurrent-queued") : ticket.phase)},
                });
            }

            // Every concurrent phase running machine-wide (a
            // held slot), whoever runs it.
            nlohmann::json concurrent_phases = nlohmann::json::array();
            for (const auto& slot : Orchestrator::list_gate_slots(Orchestrator::gate_slot_dir(gate_dir), /*prune=*/false))
            {
                const bool alive = !slot.pid.has_value() ||
                    Orchestrator::gate_ticket_holder_state(*slot.pid, slot.start_time) != Orchestrator::GateTicketHolder::Dead;
                concurrent_phases.push_back(nlohmann::json{
                    {"slot", kaarne::utf8_string(slot.path.filename())},
                    {"jobId", slot.daemon ? nlohmann::json(slot.job_id) : nlohmann::json(nullptr)},
                    {"sessionId", slot.daemon && !slot.session_id.empty() ? nlohmann::json(slot.session_id) : nlohmann::json(nullptr)},
                    {"owner", slot.owner},
                    {"holderAlive", alive},
                });
            }
            // Every web run in flight machine-wide (a held web slot).
            nlohmann::json web_slots = nlohmann::json::array();
            for (const auto& slot : Orchestrator::list_gate_slots(Orchestrator::web_slot_dir(gate_dir), /*prune=*/false))
            {
                const bool alive = !slot.pid.has_value() ||
                    Orchestrator::gate_ticket_holder_state(*slot.pid, slot.start_time) != Orchestrator::GateTicketHolder::Dead;
                web_slots.push_back(nlohmann::json{
                    {"slot", kaarne::utf8_string(slot.path.filename())},
                    {"jobId", slot.daemon ? nlohmann::json(slot.job_id) : nlohmann::json(nullptr)},
                    {"sessionId", slot.daemon && !slot.session_id.empty() ? nlohmann::json(slot.session_id) : nlohmann::json(nullptr)},
                    {"owner", slot.owner},
                    {"holderAlive", alive},
                });
            }
            std::stable_sort(gate_entries.begin(), gate_entries.end(), [](const nlohmann::json& a, const nlohmann::json& b) {
                return a.at("queuePosition").get<int>() < b.at("queuePosition").get<int>();
            });
            for (auto& entry : gate_entries)
            {
                queued.push_back(std::move(entry));
            }
            for (auto& entry : other_entries)
            {
                queued.push_back(std::move(entry));
            }

            // A coarse, non-authoritative estimate ONLY: both wait
            // mechanisms (BUILD ETIQUETTE's 30s poll, the unified gate's 5s poll)
            // re-check on a fixed cadence rather than tracking real
            // remaining work, so there is no principled "time left" this
            // could report -- this is "roughly how many etiquette
            // re-checks stand between now and an empty queue", not a
            // promise, and 0 whenever nothing is queued or blocked.
            int eta_sec = 0;
            if (!queued.empty() || ninja_count >= 2 || !test_processes.empty() || gate_held)
            {
                eta_sec = static_cast<int>(30 * std::max<std::size_t>(1, queued.size()));
            }
            // A
            // running test job with a live `[n/total]` counter knows how long
            // it has left: the phase's remaining cases x median per-case
            // seconds (+ the median exclusive phase while it is still in the
            // concurrent one, when history has one). etaSec is never LOWER
            // than that -- the machine is busy at least that long.
            if (snapshot)
            {
                for (const auto& running_row : snapshot->running)
                {
                    const auto progress = build_job_case_progress(running_row, [&]() { return snapshot->recent_jobs; });
                    if (!progress.phase_eta_sec)
                    {
                        continue;
                    }
                    double remaining = static_cast<double>(*progress.phase_eta_sec);
                    if (progress.phase == "concurrent" && snapshot->exclusive_phase_sec)
                    {
                        remaining += *snapshot->exclusive_phase_sec;
                    }
                    eta_sec = std::max(eta_sec, static_cast<int>(remaining + 0.5));
                }
            }

            // The numbers the third etiquette condition reads.
            const MachineLoadStatus load = machine_load_status();
            // read-only, capped count + bytes of the scratch left directly under the build root.
            const std::filesystem::path build_root_for_litter = Orchestrator::build_root();
            const Orchestrator::BuildRootLitter litter = Orchestrator::scan_build_root_litter(build_root_for_litter);
            // COMMIT-WATCHDOG: the machine's commit headroom -- what the Windows low-virtual-memory popup is
            // about -- null where the platform does not report it (POSIX: not covered, Platform/SystemInfo.hpp).
            const auto commit = Platform::system_commit();
            nlohmann::json structured{
                {"machine",
                 nlohmann::json{
                     // The list is under `kaarneTests`, one key.
                     {"kaarneTests", kaarne_tests},
                     {"ninja", ninja_count},
                     {"commitFreeBytes", commit ? nlohmann::json(commit->free_bytes()) : nlohmann::json(nullptr)},
                     {"commitLimitBytes", commit ? nlohmann::json(commit->limit_bytes) : nlohmann::json(nullptr)},
                     {"cpuPct", load.cpu_pct ? nlohmann::json(*load.cpu_pct) : nlohmann::json(nullptr)},
                     {"nodeProcesses", load.node_processes},
                     {"foreignLoad",
                      nlohmann::json{{"cpuSustained", load.cpu_sustained},
                          {"nodeFlood", load.node_flood},
                          {"cpuThresholdPct", kForeignLoadCpuPercent},
                          {"nodeThreshold", kForeignLoadNodeProcesses},
                          {"hysteresisSec", static_cast<int>(foreign_load_hysteresis().count() / 1000)}}},
                     {"gateLock", gate_lock_json},
                     {"queued", queued},
                     {"etaSec", eta_sec},
                     {"concurrentPhases", concurrent_phases},
                     {"concurrentPhaseSlots", Orchestrator::resolve_test_concurrency_concurrent().value},
                     {"webSlots", web_slots},
                     {"webSlotCapacity", Orchestrator::resolve_web_test_concurrency().value},
                     {"buildRootLitter",
                      nlohmann::json{{"root", kaarne::utf8_string(build_root_for_litter)},
                          {"entries", litter.entries},
                          {"count", litter.count},
                          {"bytes", litter.bytes},
                          {"truncated", litter.truncated},
                          {"sample", litter.sample}}},
                 }},
            };
            // Every tool response is the MCP envelope (tool_result,
            // ToolHelpers.hpp) -- a bare json object here (byte-identical
            // to what wait_for_build_job/build_job_row_json return before
            // THEY get wrapped the same way) would leave a caller's own
            // `.at("structuredContent")` throwing json::out_of_range,
            // exactly like every other action on this tool already avoids.
            std::string text = "machine: kaarneTests=" + std::to_string(kaarne_tests.size()) + " ninja=" + std::to_string(ninja_count) +
                " commitFreeGiB=" + (commit ? std::to_string(commit->free_bytes() / (1024ULL * 1024ULL * 1024ULL)) : std::string("?")) +
                " cpuPct=" + (load.cpu_pct ? std::to_string(*load.cpu_pct) : std::string("?")) +
                " nodeProcesses=" + std::to_string(load.node_processes) + " gateLock.held=" + (gate_held ? "true" : "false") + " queued=" + std::to_string(queued.size()) +
                " concurrentPhases=" + std::to_string(concurrent_phases.size()) + " webSlots=" + std::to_string(web_slots.size()) + "/" +
                std::to_string(Orchestrator::resolve_web_test_concurrency().value) + "\n";
            if (litter.count > 0)
            {
                text += "buildRootLitter: " + std::to_string(litter.count) + " scratch entries under " + kaarne::utf8_string(build_root_for_litter) + " (" +
                    std::to_string(litter.bytes) + " bytes" + (litter.truncated ? ", lower bound" : "") + ") -- owner to clear\n";
            }
            return MachineStatusParts{std::move(structured), std::move(text)};
        }

        [[nodiscard]] nlohmann::json build_machine_status_json(ToolDeps& deps)
        {
            auto parts = build_machine_status_parts(deps);
            return tool_result(std::move(parts.text), std::move(parts.structured));
        }

        [[nodiscard]] std::expected<nlohmann::json, Error> handle_build_status_action(
            ToolDeps& deps, const nlohmann::json& arguments, const CallContext&)
        {
            // No `jobId` (absent or explicit null) means
            // "the machine", not "an error"; `jobId` present-but-wrong-typed
            // still refuses the same way it always has, below.
            if (!arguments.contains("jobId") || arguments.at("jobId").is_null())
            {
                return build_machine_status_json(deps);
            }
            auto job_id = invalid_params(require_field<std::string>(arguments, "jobId"), "build action=\"status\" requires a string `jobId`");
            if (!job_id)
            {
                return std::unexpected(std::move(job_id).error());
            }
            auto until = parse_until_argument(arguments, "status");
            if (!until)
            {
                return std::unexpected(std::move(until).error());
            }
            auto include_tail = parse_tail_argument(arguments, "status");
            if (!include_tail)
            {
                return std::unexpected(std::move(include_tail).error());
            }
            // `fields` (optional
            // array of strings) adds sections to the row; "cases" = the job's
            // per-case ledger counts + its fail/incomplete cases (bounded; the
            // full list pages via GET /api/build-jobs/:id/cases).
            bool want_cases = false;
            if (arguments.contains("fields") && !arguments.at("fields").is_null())
            {
                const auto& fields = arguments.at("fields");
                if (!fields.is_array())
                {
                    return std::unexpected(make_invalid_params("build action=\"status\": `fields` must be an array of strings (known: \"cases\")"));
                }
                for (const auto& field : fields)
                {
                    if (!field.is_string() || field.get<std::string>() != "cases")
                    {
                        return std::unexpected(make_invalid_params(
                            "build action=\"status\": unknown `fields` entry " + field.dump() + " (known: \"cases\")"));
                    }
                    want_cases = true;
                }
            }
            auto result = wait_for_build_job(deps, *job_id, clamp_wait_argument(arguments), *until, *include_tail);
            if (!result || !want_cases)
            {
                return result;
            }
            // One short indexed read on the dispatch connection (the wait above
            // has already re-taken dispatch_mutex_), same tier as every GET.
            auto cases = build_job_cases_section_json(deps.db, *job_id);
            if (!cases)
            {
                return std::unexpected(make_internal_error(cases.error().message));
            }
            std::string line = "cases: ";
            if (!cases->value("ingested", false))
            {
                line += "not ingested\n";
            }
            else
            {
                line += std::to_string(cases->value("cases", 0)) + " | passed " + std::to_string(cases->value("passed", 0)) + " | failed " +
                    std::to_string(cases->value("failed", 0)) + " | incomplete " + std::to_string(cases->value("incomplete", 0)) + " | skipped " +
                    std::to_string(cases->value("skipped", 0)) + (cases->value("truncated", false) ? " (truncated)" : "") + "\n";
                for (const auto& row : cases->at("notPassing"))
                {
                    line += "  " + row.at("status").get<std::string>() + " [" + row.at("phase").get<std::string>() + "] " +
                        cap_log_line(row.at("name").get<std::string>(), kCompactLineBytes) + "\n";
                }
            }
            if (result->contains("structuredContent") && result->at("structuredContent").is_object())
            {
                (*result)["structuredContent"]["cases"] = std::move(*cases);
            }
            if (result->contains("content") && result->at("content").is_array() && !result->at("content").empty() &&
                result->at("content").at(0).contains("text"))
            {
                (*result)["content"][0]["text"] = (*result)["content"][0]["text"].get<std::string>() + line;
            }
            return result;
        }

        // The re-attach primitive: block on an ALREADY-queued/running job
        // (anyone's — a lead may wait on a worker's job; the DB row is
        // shared) until `until` is satisfied, the timeout passes, or a
        // message arrives for the calling session. Same implementation as
        // status's own `wait` (wait_for_build_job); this action exists so
        // the recipe reads as what it does, with a sane default timeout
        // (900s) instead of status's "no wait unless asked".
        [[nodiscard]] std::expected<nlohmann::json, Error> handle_build_wait_action(
            ToolDeps& deps, const nlohmann::json& arguments, const CallContext&)
        {
            auto job_id = invalid_params(require_field<std::string>(arguments, "jobId"), "build action=\"wait\" requires a string `jobId`");
            if (!job_id)
            {
                return std::unexpected(std::move(job_id).error());
            }
            auto until = parse_until_argument(arguments, "wait");
            if (!until)
            {
                return std::unexpected(std::move(until).error());
            }
            auto include_tail = parse_tail_argument(arguments, "wait");
            if (!include_tail)
            {
                return std::unexpected(std::move(include_tail).error());
            }
            return wait_for_build_job(deps, *job_id, wait_action_timeout_argument(arguments), *until, *include_tail);
        }

        // action="cancel". Thin: the real
        // two-tier discipline lives in cancel_build_job (this file, below
        // register_build_tools — exported via ToolsBuild.hpp so the same
        // primitive is reachable from a session's own stop/reap hooks, not
        // just this action). Any `wait` given long-polls the SAME way
        // action="status"/the run actions do, since a cancel through the
        // live-handle path (BuildJobRegistry) only REQUESTS termination —
        // the job's own background thread is what actually flips the row
        // to 'cancelled' once its wait() loop observes the exit.
        [[nodiscard]] std::expected<nlohmann::json, Error> handle_build_cancel_action(
            ToolDeps& deps, const nlohmann::json& arguments, const CallContext&)
        {
            auto job_id = invalid_params(require_field<std::string>(arguments, "jobId"), "build action=\"cancel\" requires a string `jobId`");
            if (!job_id)
            {
                return std::unexpected(std::move(job_id).error());
            }
            auto until = parse_until_argument(arguments, "cancel");
            if (!until)
            {
                return std::unexpected(std::move(until).error());
            }
            auto include_tail = parse_tail_argument(arguments, "cancel");
            if (!include_tail)
            {
                return std::unexpected(std::move(include_tail).error());
            }
            std::expected<void, Error> cancelled;
            {
                // A cancel may wait (bounded) for a stalled job thread -- never under the dispatch mutex.
                UnlockForSlowIo unlocked(deps.dispatch_mutex_held_by_caller, deps.note_dispatch_unlocked_ms, deps.dispatch_holder_for_caller);
                cancelled = cancel_build_job(deps.write_queue, *job_id);
            }
            if (!cancelled)
            {
                return std::unexpected(std::move(cancelled).error());
            }
            return wait_for_build_job(deps, *job_id, clamp_wait_argument(arguments), *until, *include_tail);
        }

        // The manual
        // half of gate attestation, for a gate run by hand under the GATE
        // PROTOCOL (one foreground kaarne_tests.exe under the .gate-lock)
        // until profiles switch to `build action=test`.
        // Refuses — with the reason — rather than ever recording something
        // it can't stand behind:
        //   * a caller with no owning session (an attestation belongs to
        //     the session that ran the gate);
        //   * STALE COMMIT: `commit` must resolve, in the caller's own
        //     worktree, to that worktree's CURRENT HEAD — you attest the
        //     tree you actually have checked out, never some other sha;
        //   * FOREIGN LOG: `gateLog` must live under the caller's own
        //     worktree, its own central build dir (worktree_build_dir), its
        //     own build-job log dir, or build_root()/evidence/<taskId>/ for
        //     a <taskId> this session's own origin IS or has `worked_in`
        //     — a Verifier must not treat the
        //     Implementer's gate log as its own;
        //   * a log whose mtime is not after the commit's committer time;
        //   * RED/absent result: no parseable `[doctest] test cases:` line,
        //     any failed case, or zero cases;
        //   * a FILTERED run (a doctest -tc=/-ts=/-sf= option on a command
        //     echo in the log), and a case count BELOW the highest
        //     attestation on the commit's own LINEAGE (the commit itself or
        //     an ancestor -- never a sibling branch's) -- a partial run is
        //     not a full gate. Both judged by the function the daemon's
        //     automatic attestation shares (judge_and_record_gate_attestation).
        [[nodiscard]] std::expected<nlohmann::json, Error> handle_build_attest_rebased_web_only(
            ToolDeps& deps, const nlohmann::json& arguments);

        [[nodiscard]] std::expected<nlohmann::json, Error> handle_build_attest_action(
            ToolDeps& deps, const nlohmann::json& arguments, const CallContext&)
        {
            // `webJobId` selects the
            // rebased-web-only path. Without it, everything below is the
            // plain attest, unchanged.
            if (arguments.is_object() && arguments.contains("webJobId"))
            {
                return handle_build_attest_rebased_web_only(deps, arguments);
            }
            auto commit_arg = invalid_params(
                require_field<std::string>(arguments, "commit"),
                "build action=\"attest\" requires a string `commit` (the sha your gate ran against — your worktree's HEAD)");
            if (!commit_arg)
            {
                return std::unexpected(std::move(commit_arg).error());
            }
            auto gate_log_arg = invalid_params(
                require_field<std::string>(arguments, "gateLog"),
                "build action=\"attest\" requires a string `gateLog` (absolute path to the log YOUR gate run wrote)");
            if (!gate_log_arg)
            {
                return std::unexpected(std::move(gate_log_arg).error());
            }
            if (!deps.own_agent_session_id)
            {
                return std::unexpected(make_invalid_params(
                    "build action=\"attest\": only an agent session can attest a gate — an attestation belongs to the "
                    "session that ran it, and the bare operator has none"));
            }
            auto caller = resolve_build_caller_context(deps, arguments, "attest");
            if (!caller)
            {
                return std::unexpected(std::move(caller).error());
            }
            const auto refuse = [](const std::string& why) -> std::expected<nlohmann::json, Error> {
                return std::unexpected(make_invalid_params("build action=\"attest\" refused — " + why));
            };

            const std::filesystem::path working_path = kaarne::path_from_utf8(caller->working_dir);
            std::expected<std::string, Error> head = std::unexpected(Error{});
            std::expected<std::string, Error> commit_sha = std::unexpected(Error{});
            std::expected<std::int64_t, Error> commit_time = std::unexpected(Error{});
            {
                UnlockForSlowIo unlocked(deps.dispatch_mutex_held_by_caller, deps.note_dispatch_unlocked_ms, deps.dispatch_holder_for_caller);
                head = Orchestrator::resolve_commit(working_path, "HEAD");
                commit_sha = Orchestrator::resolve_commit(working_path, *commit_arg + "^{commit}");
                if (commit_sha)
                {
                    commit_time = Orchestrator::resolve_commit_time(working_path, *commit_sha);
                }
            }
            if (!commit_sha || !Storage::is_full_commit_sha(*commit_sha))
            {
                return refuse(
                    "`commit` \"" + *commit_arg + "\" does not resolve to a commit in your worktree (\"" + caller->working_dir +
                    "\")" + (commit_sha ? std::string{} : ": " + commit_sha.error().message));
            }
            if (!head)
            {
                return std::unexpected(make_internal_error(
                    "build action=\"attest\": `git rev-parse HEAD` failed in \"" + caller->working_dir + "\": " + head.error().message));
            }
            if (lowercase_ascii(*commit_sha) != lowercase_ascii(*head))
            {
                return refuse(
                    "stale commit: `commit` resolves to " + *commit_sha + " but your worktree's HEAD is " + *head +
                    " — you can only attest the commit your own worktree has checked out right now (after a rebase or a "
                    "new commit, re-run the gate on the new HEAD)");
            }
            if (!commit_time)
            {
                return std::unexpected(make_internal_error(
                    "build action=\"attest\": could not read commit " + *commit_sha + "'s timestamp: " + commit_time.error().message));
            }

            const std::filesystem::path log_path = kaarne::path_from_utf8(*gate_log_arg);
            if (!log_path.is_absolute())
            {
                return refuse("`gateLog` \"" + *gate_log_arg + "\" is not an absolute path");
            }
            std::error_code fs_ec;
            if (!std::filesystem::is_regular_file(log_path, fs_ec) || fs_ec)
            {
                return refuse("`gateLog` \"" + *gate_log_arg + "\" does not exist (or is not a regular file)");
            }

            const std::filesystem::path own_build_dir = Orchestrator::worktree_build_dir(working_path);
            const std::filesystem::path own_job_log_dir = build_job_log_dir(working_path);
            const std::filesystem::path evidence_root_dir = Orchestrator::build_root() / "evidence";
            const std::string normalized_log = Storage::normalize_path(*gate_log_arg);
            bool owned = path_equal_or_under(normalized_log, Storage::normalize_path(caller->working_dir)) ||
                path_equal_or_under(normalized_log, Storage::normalize_path(kaarne::utf8_string(own_build_dir))) ||
                path_equal_or_under(normalized_log, Storage::normalize_path(kaarne::utf8_string(own_job_log_dir)));

            // The WORKER RULES require the evidence copy under
            // build_root()/evidence/<taskId>/ BEFORE anything can delete a
            // build dir — that copy is the durable one, and got refused
            // here as a "foreign log" since it isn't under any of the
            // three roots above. Accept it too, but only for a <taskId>
            // this SAME session is actually linked to — its own origin
            // task (the 'spawned' work_link resolve_build_caller_context's
            // own origin_kind/origin_id already reads) or any task it has
            // since `worked_in` (ToolsMemory.cpp's per-touch link) —
            // mirroring the exact "spawned or worked_in to this session"
            // check ApiRoutes.cpp's/ToolsWork.cpp's own self-close logic
            // already uses, just walked from the session's side via
            // list_backlinks rather than the task's. An arbitrary path (or
            // another task's evidence dir) still falls straight through to
            // the refusal below.
            if (!owned)
            {
                if (auto evidence_rel = Storage::repo_relative_path(kaarne::utf8_string(evidence_root_dir), *gate_log_arg);
                    evidence_rel && evidence_rel->find('/') != std::string::npos)
                {
                    const std::string task_id_from_path = evidence_rel->substr(0, evidence_rel->find('/'));
                    auto own_task_links = Storage::list_backlinks(deps.db, "session", caller->session_id);
                    if (!own_task_links)
                    {
                        return std::unexpected(make_internal_error(own_task_links.error().message));
                    }
                    for (const auto& link : *own_task_links)
                    {
                        if (link.owner_kind == "task" && link.owner_id == task_id_from_path &&
                            (link.relation == "spawned" || link.relation == "worked_in"))
                        {
                            owned = true;
                            break;
                        }
                    }
                }
            }
            if (!owned)
            {
                return refuse(
                    "foreign log: \"" + *gate_log_arg + "\" is not under your own worktree (\"" + caller->working_dir +
                    "\"), your own build dir (\"" + kaarne::utf8_string(own_build_dir) + "\"), your own build-job log dir (\"" +
                    kaarne::utf8_string(own_job_log_dir) + "\"), or the evidence dir for a task you own or worked in (\"" +
                    kaarne::utf8_string(evidence_root_dir) +
                    "/<taskId>/\") — a gate log another session produced (e.g. the Implementer's), or another task's evidence "
                    "dir, is not your gate; run the full gate yourself, then attest the log it wrote (not an evidence copy) "
                    "or copy it into YOUR OWN task's evidence dir first");
            }

            const auto log_mtime = std::filesystem::last_write_time(log_path, fs_ec);
            if (fs_ec)
            {
                return std::unexpected(make_internal_error(
                    "build action=\"attest\": could not read \"" + *gate_log_arg + "\"'s mtime: " + fs_ec.message()));
            }
            const auto log_seconds = std::chrono::duration_cast<std::chrono::seconds>(
                                         std::chrono::clock_cast<std::chrono::system_clock>(log_mtime).time_since_epoch())
                                         .count();
            if (log_seconds <= *commit_time)
            {
                return refuse(
                    "stale log: \"" + *gate_log_arg + "\" was last written at unix " + std::to_string(log_seconds) +
                    ", not after commit " + *commit_sha + "'s own timestamp (unix " + std::to_string(*commit_time) +
                    ") — a log written before the commit existed cannot be a gate of it");
            }

            // The judgement itself (summary, filtered-run detection, the
            // per-lineage count watermark, the write) is the SAME function the
            // daemon's automatic attestation calls.
            GateAttestationRequest request;
            request.session_id = caller->session_id;
            request.commit_sha = *commit_sha;
            request.source = "manual";
            request.log_path = *gate_log_arg;
            request.repo_id = caller->repo_id;
            request.working_dir = working_path;
            request.enforce_count_watermark = true;
            GateAttestationDecision decision;
            {
                UnlockForSlowIo unlocked(deps.dispatch_mutex_held_by_caller, deps.note_dispatch_unlocked_ms, deps.dispatch_holder_for_caller);
                {
                    std::ifstream log_in(log_path, std::ios::binary);
                    std::ostringstream log_buffer;
                    log_buffer << log_in.rdbuf();
                    request.log_text = log_buffer.str();
                }
                request.summary = find_doctest_summary_in_text(request.log_text);
                decision = judge_and_record_gate_attestation(deps.write_queue, request);
                if (decision.internal_error.empty() && decision.refusal.empty())
                {
                    // The change row (+ a Verifier's review). Best-effort.
                    (void)record_gated_change_best_effort(deps.write_queue,
                        GatedChangeRequest{.session_id = caller->session_id,
                            .head_sha = *commit_sha,
                            .attestation_id = decision.attestation_id,
                            .origin_kind = caller->origin_kind,
                            .origin_id = caller->origin_id,
                            .repo_id = caller->repo_id,
                            .working_dir = working_path});
                }
            }
            if (!decision.internal_error.empty())
            {
                return std::unexpected(make_internal_error(decision.internal_error));
            }
            if (!decision.refusal.empty())
            {
                return refuse("`gateLog` \"" + *gate_log_arg + "\": " + decision.refusal);
            }
            const std::optional<DoctestGateSummary>& summary = request.summary;
            const std::string* attestation_id = &decision.attestation_id;

            const std::string sha_lower = lowercase_ascii(*commit_sha);
            return tool_result(
                "gate attestation " + *attestation_id + " recorded: session " + caller->session_id + " gated commit " + sha_lower +
                    " green (" + summary->line + ")\n",
                nlohmann::json{
                    {"attestationId", *attestation_id},
                    {"sessionId", caller->session_id},
                    {"commit", sha_lower},
                    {"source", "manual"},
                    {"logPath", *gate_log_arg},
                    {"casesTotal", summary->total},
                    {"casesFailed", 0},
                    {"summaryLine", summary->line},
                });
        }

        // A C++ item's full
        // gate (`jobId`) ran on S_old; the primary tip then moved web-only;
        // the Verifier rebased to N (its worktree HEAD) and web-tested N
        // (`webJobId`). This records ONE scope="full" attestation for
        // (N, this session) -- which the merge hook and REPORT-GATE then
        // admit exactly like any full row -- only when ALL of:
        //   ownership: both jobs are THIS session's own;
        //   job shape: `jobId` a top-level test|all job, `webJobId` a
        //     top-level plain webtest job (never scope="browser");
        //   green: both succeeded with verdict green (green_after_rerun for
        //     the full gate too), and the full gate holds its OWN green full
        //     attestation (build_job_id == jobId: the daemon's summary,
        //     filtered-run and count judgement already passed on it);
        //   shas: the full gate's headSha is S_old != N; the webtest's
        //     headSha is exactly N;
        //   freshness: the WEBTEST log was written after N's commit time
        //     (the stale-log rule, applied to the run that tested N), and
        //     the full-gate log after S_old's (unchanged rule, on S_old);
        //   (a) / (b): verify_rebased_web_only (RebasedWebOnly.hpp).
        // Every refusal names which of these failed. The marker, both ids,
        // S_old and B_old ride in the row's build_job_id
        // (Storage::format_rebased_web_only_marker -- no schema change).
        [[nodiscard]] std::expected<std::int64_t, std::string> file_mtime_unix_seconds(const std::string& path_text)
        {
            const std::filesystem::path path = kaarne::path_from_utf8(path_text);
            std::error_code ec;
            if (path_text.empty() || !std::filesystem::is_regular_file(path, ec) || ec)
            {
                return std::unexpected("\"" + path_text + "\" does not exist (or is not a regular file)");
            }
            const auto mtime = std::filesystem::last_write_time(path, ec);
            if (ec)
            {
                return std::unexpected("could not read \"" + path_text + "\"'s mtime: " + ec.message());
            }
            return std::chrono::duration_cast<std::chrono::seconds>(std::chrono::clock_cast<std::chrono::system_clock>(mtime).time_since_epoch())
                .count();
        }

        [[nodiscard]] std::expected<nlohmann::json, Error> handle_build_attest_rebased_web_only(ToolDeps& deps, const nlohmann::json& arguments)
        {
            constexpr std::string_view kWhat = "build action=\"attest\" (rebased-web-only)";
            const auto string_arg = [&](const char* name) -> std::optional<std::string> {
                if (auto it = arguments.find(name); it != arguments.end() && it->is_string() && !it->get<std::string>().empty())
                {
                    return it->get<std::string>();
                }
                return std::nullopt;
            };
            const std::optional<std::string> commit_arg = string_arg("commit");
            const std::optional<std::string> job_id = string_arg("jobId");
            const std::optional<std::string> web_job_id = string_arg("webJobId");
            if (!web_job_id)
            {
                return std::unexpected(make_invalid_params(std::string(kWhat) + " requires `webJobId` to be a non-empty string (the id of YOUR "
                                                                                "green `build action=webtest` job on `commit`)"));
            }
            if (!commit_arg)
            {
                return std::unexpected(make_invalid_params(
                    std::string(kWhat) + " requires a string `commit` (the rebased sha -- your worktree's HEAD)"));
            }
            if (!job_id)
            {
                return std::unexpected(make_invalid_params(std::string(kWhat) + " requires a string `jobId` (YOUR green full-gate `build "
                                                                                "action=test` job, run on the pre-rebase sha)"));
            }
            std::optional<std::string> gate_log_arg;
            if (auto it = arguments.find("gateLog"); it != arguments.end() && !it->is_null())
            {
                if (!it->is_string())
                {
                    return std::unexpected(make_invalid_params(std::string(kWhat) + ": `gateLog` must be a string when given"));
                }
                gate_log_arg = it->get<std::string>();
            }
            if (!deps.own_agent_session_id)
            {
                return std::unexpected(make_invalid_params(std::string(kWhat) +
                    ": only an agent session can attest a gate — an attestation belongs to the session that ran it, and the bare operator has none"));
            }
            auto caller = resolve_build_caller_context(deps, arguments, "attest");
            if (!caller)
            {
                return std::unexpected(std::move(caller).error());
            }
            const auto refuse = [&](const std::string& why) -> std::expected<nlohmann::json, Error> {
                return std::unexpected(make_invalid_params(std::string(kWhat) + " refused — " + why));
            };
            const std::filesystem::path working_path = kaarne::path_from_utf8(caller->working_dir);

            // Everything below reads git, the filesystem and the DB (through
            // the write queue) and writes one row: all of it with
            // dispatch_mutex_ released.
            struct Outcome
            {
                std::string refusal;
                std::string internal_error;
                std::string attestation_id;
                std::string new_sha;
                Storage::BuildJobRow gate_job;
                Storage::BuildJobRow web_job;
                Storage::GateAttestationRow gate_attestation;
                RebasedWebOnlyCheck check;
                std::string marker;
            } out;
            {
                UnlockForSlowIo unlocked(deps.dispatch_mutex_held_by_caller, deps.note_dispatch_unlocked_ms, deps.dispatch_holder_for_caller);
                unlocked.expect_up_to(std::chrono::seconds(40));
                [&]() {
                    // The commit: must be the worktree's HEAD (as for a plain attest).
                    auto head = Orchestrator::resolve_commit(working_path, "HEAD");
                    auto commit_sha = Orchestrator::resolve_commit(working_path, *commit_arg + "^{commit}");
                    if (!commit_sha || !Storage::is_full_commit_sha(*commit_sha))
                    {
                        out.refusal = "`commit` \"" + *commit_arg + "\" does not resolve to a commit in your worktree (\"" + caller->working_dir +
                            "\")" + (commit_sha ? std::string{} : ": " + commit_sha.error().message);
                        return;
                    }
                    if (!head)
                    {
                        out.internal_error = "`git rev-parse HEAD` failed in \"" + caller->working_dir + "\": " + head.error().message;
                        return;
                    }
                    out.new_sha = lowercase_ascii(*commit_sha);
                    if (out.new_sha != lowercase_ascii(*head))
                    {
                        out.refusal = "stale commit: `commit` resolves to " + out.new_sha + " but your worktree's HEAD is " + *head +
                            " — attest the rebased sha your worktree has checked out right now";
                        return;
                    }

                    // The two jobs.
                    const auto load_job = [&](const std::string& id, Storage::BuildJobRow& into, std::string_view field) -> bool {
                        auto row = deps.write_queue.submit([&](Storage::Database& db) { return Storage::get_build_job(db, id); }).get();
                        if (!row)
                        {
                            out.internal_error = row.error().message;
                            return false;
                        }
                        if (!row->has_value())
                        {
                            out.refusal = "`" + std::string(field) + "` \"" + id + "\" does not name a build job";
                            return false;
                        }
                        into = std::move(**row);
                        return true;
                    };
                    if (!load_job(*job_id, out.gate_job, "jobId") || !load_job(*web_job_id, out.web_job, "webJobId"))
                    {
                        return;
                    }
                    const Storage::BuildJobRow& gate = out.gate_job;
                    const Storage::BuildJobRow& web = out.web_job;
                    // ownership
                    if (gate.session_id != caller->session_id)
                    {
                        out.refusal = "ownership: the full-gate job " + gate.job_id + " belongs to session \"" + gate.session_id +
                            "\", not yours (" + caller->session_id + ") — another session's gate is not your gate";
                        return;
                    }
                    if (web.session_id != caller->session_id)
                    {
                        out.refusal = "ownership: the webtest job " + web.job_id + " belongs to session \"" + web.session_id + "\", not yours (" +
                            caller->session_id + ") — run `build action=webtest` yourself on " + out.new_sha.substr(0, 12);
                        return;
                    }
                    // job shape
                    if ((gate.action != "test" && gate.action != "all") || !gate.attempt_of.empty())
                    {
                        out.refusal = "job shape: `jobId` " + gate.job_id + " is a `" + gate.action + "` job" +
                            (gate.attempt_of.empty() ? std::string{} : " (a rerun child of " + gate.attempt_of + ")") +
                            ", not a top-level full gate (`build action=test` or `all`)";
                        return;
                    }
                    if (web.action != "webtest" || !web.attempt_of.empty() || web_test_scope_of_row(web).browser)
                    {
                        out.refusal = "job shape: `webJobId` " + web.job_id + " is not a top-level plain `build action=webtest` job (action `" +
                            web.action + "`" + (web_test_scope_of_row(web).browser ? ", scope=browser is advisory" : std::string{}) + ")";
                        return;
                    }
                    // green
                    if (gate.status != "succeeded" || (gate.verdict != "green" && gate.verdict != "green_after_rerun"))
                    {
                        out.refusal = "not green: the full-gate job " + gate.job_id + " ended status " + gate.status + ", verdict " +
                            (gate.verdict.empty() ? std::string("none") : gate.verdict) + " — only a green full gate can stand";
                        return;
                    }
                    if (web.status != "succeeded" || web.verdict != "green")
                    {
                        out.refusal = "not green: the webtest job " + web.job_id + " ended status " + web.status + ", verdict " +
                            (web.verdict.empty() ? std::string("none") : web.verdict) + " — the web tests on the rebased sha must be green";
                        return;
                    }
                    // shas
                    if (!Storage::is_full_commit_sha(gate.head_sha))
                    {
                        out.refusal = "sha: the full-gate job " + gate.job_id + " recorded no headSha";
                        return;
                    }
                    const std::string old_sha = lowercase_ascii(gate.head_sha);
                    if (old_sha == out.new_sha)
                    {
                        out.refusal = "sha: the full-gate job " + gate.job_id + " ran on " + out.new_sha.substr(0, 12) +
                            " itself — nothing was rebased; its own attestation already covers it (no `webJobId` needed)";
                        return;
                    }
                    if (lowercase_ascii(web.head_sha) != out.new_sha)
                    {
                        out.refusal = "sha: the webtest job " + web.job_id + " ran on " +
                            (web.head_sha.empty() ? std::string("an unknown sha") : web.head_sha) + ", not on " + out.new_sha +
                            " — web-test the exact rebased sha";
                        return;
                    }
                    // the full gate's own green full attestation (summary / filter / count already judged)
                    auto rows = deps.write_queue
                                    .submit([&](Storage::Database& db) { return Storage::list_gate_attestations_for_commit(db, old_sha); })
                                    .get();
                    if (!rows)
                    {
                        out.internal_error = rows.error().message;
                        return;
                    }
                    const auto own = std::find_if(rows->begin(), rows->end(), [&](const Storage::GateAttestationRow& row) {
                        return row.scope == "full" && row.session_id == caller->session_id && row.build_job_id == gate.job_id;
                    });
                    if (own == rows->end())
                    {
                        out.refusal = "not green: the full-gate job " + gate.job_id + " holds no green full attestation of its own for " +
                            old_sha.substr(0, 12) + " (its summary.attestation says why it was skipped) — it cannot stand for another sha";
                        return;
                    }
                    out.gate_attestation = *own;
                    if (gate_log_arg && Storage::normalize_path(*gate_log_arg) != Storage::normalize_path(gate.log_path))
                    {
                        out.refusal = "`gateLog` \"" + *gate_log_arg + "\" is not the full-gate job's own log (\"" + gate.log_path +
                            "\") — omit `gateLog` on this path; the logs are read from the two jobs";
                        return;
                    }

                    // freshness
                    auto new_time = Orchestrator::resolve_commit_time(working_path, out.new_sha);
                    auto old_time = Orchestrator::resolve_commit_time(working_path, old_sha);
                    if (!new_time || !old_time)
                    {
                        out.internal_error = "could not read the commit timestamps: " + (new_time ? old_time.error().message : new_time.error().message);
                        return;
                    }
                    auto web_log_time = file_mtime_unix_seconds(web.log_path);
                    if (!web_log_time)
                    {
                        out.refusal = "freshness: the webtest job's log " + web_log_time.error();
                        return;
                    }
                    if (*web_log_time <= *new_time)
                    {
                        out.refusal = "freshness: stale log: the webtest job's log \"" + web.log_path + "\" was last written at unix " +
                            std::to_string(*web_log_time) + ", not after commit " + out.new_sha + "'s own timestamp (unix " +
                            std::to_string(*new_time) + ") — a log written before the commit existed cannot be a test of it";
                        return;
                    }
                    auto gate_log_time = file_mtime_unix_seconds(gate.log_path);
                    if (!gate_log_time)
                    {
                        out.refusal = "freshness: the full-gate job's log " + gate_log_time.error();
                        return;
                    }
                    if (*gate_log_time <= *old_time)
                    {
                        out.refusal = "freshness: stale log: the full-gate job's log \"" + gate.log_path + "\" was last written at unix " +
                            std::to_string(*gate_log_time) + ", not after the pre-rebase commit " + old_sha + "'s own timestamp (unix " +
                            std::to_string(*old_time) + ") — a log written before the commit existed cannot be a gate of it";
                        return;
                    }

                    // (a) + (b)
                    out.check = verify_rebased_web_only(working_path, old_sha, out.new_sha);
                    if (!out.check.ok)
                    {
                        out.refusal = out.check.failed == "a" || out.check.failed == "b" ? out.check.reason
                                                                                          : "(" + out.check.failed + ") " + out.check.reason;
                        return;
                    }

                    // The row.
                    out.marker = Storage::format_rebased_web_only_marker(Storage::RebasedWebOnlyMarker{.gate_job_id = gate.job_id,
                        .web_job_id = web.job_id,
                        .old_sha = old_sha,
                        .old_base_sha = out.check.old_base_sha});
                    const Storage::GateAttestationDraft draft{
                        .session_id = caller->session_id,
                        .commit_sha = out.new_sha,
                        .source = "manual",
                        .log_path = out.gate_attestation.log_path.empty() ? gate.log_path : out.gate_attestation.log_path,
                        .cases_total = out.gate_attestation.cases_total,
                        .cases_failed = 0,
                        .repo_id = caller->repo_id,
                        .build_job_id = out.marker,
                    };
                    auto created = deps.write_queue.submit([&](Storage::Database& db) { return create_gate_attestation_and_wake(db, draft); }).get();
                    if (!created)
                    {
                        out.internal_error = created.error().message;
                        return;
                    }
                    out.attestation_id = *created;
                    // The change row (+ a Verifier's review). Best-effort.
                    (void)record_gated_change_best_effort(deps.write_queue,
                        GatedChangeRequest{.session_id = caller->session_id,
                            .head_sha = out.new_sha,
                            .attestation_id = out.attestation_id,
                            .origin_kind = caller->origin_kind,
                            .origin_id = caller->origin_id,
                            .repo_id = caller->repo_id,
                            .working_dir = working_path});
                }();
            }
            if (!out.internal_error.empty())
            {
                return std::unexpected(make_internal_error(std::string(kWhat) + ": " + out.internal_error));
            }
            if (!out.refusal.empty())
            {
                return refuse(out.refusal);
            }
            const std::string log_path = out.gate_attestation.log_path.empty() ? out.gate_job.log_path : out.gate_attestation.log_path;
            return tool_result("gate attestation " + out.attestation_id + " recorded (scope full, " + std::string(Storage::kRebasedWebOnlyMarker) +
                    "): session " + caller->session_id + " attests " + out.new_sha + " on full gate " + out.gate_job.job_id + " (pre-rebase " +
                    out.check.old_sha.substr(0, 12) + ", base " + out.check.old_base_sha.substr(0, 12) + ") + webtest " + out.web_job.job_id +
                    "; the tip moved web-only " + out.check.old_base_sha.substr(0, 12) + ".." + out.check.new_parent_sha.substr(0, 12) +
                    " and the non-web diff is byte-identical (" + std::to_string(out.check.non_web_diff_bytes) + " bytes)\n",
                nlohmann::json{
                    {"attestationId", out.attestation_id},
                    {"sessionId", caller->session_id},
                    {"commit", out.new_sha},
                    {"source", "manual"},
                    {"scope", "full"},
                    {"marker", std::string(Storage::kRebasedWebOnlyMarker)},
                    {"jobId", out.gate_job.job_id},
                    {"webJobId", out.web_job.job_id},
                    {"oldSha", out.check.old_sha},
                    {"oldBaseSha", out.check.old_base_sha},
                    {"newParentSha", out.check.new_parent_sha},
                    {"logPath", log_path},
                    {"webLogPath", out.web_job.log_path},
                    {"casesTotal", out.gate_attestation.cases_total ? nlohmann::json(*out.gate_attestation.cases_total) : nlohmann::json(nullptr)},
                    {"casesFailed", 0},
                    {"buildJobIdColumn", out.marker},
                });
        }
    } // namespace

    namespace
    {
        // action="reserve" | "renew": the daemon names, creates and manifests the scratch / extra-build
        // folder an agent used to invent under the build root (BuildReserve.hpp has every rule). Both
        // are for an agent session only (the folder is owned by a session id); neither deletes anything.

        // The calling session's row, resolved WITHOUT resolve_build_caller_context: that one refuses a
        // primary-checkout working dir and demands a recorded one, and a reserve is a folder under the
        // build root, owned by a session id, whatever checkout (or none) the session works in.
        struct ReserveCaller
        {
            std::string session_id;
            std::filesystem::path working_dir; // empty = no recorded working dir
            std::string task_id;
            std::string workspace; // "" = not known
            std::string repo;      // "" = not known
        };

        [[nodiscard]] std::expected<ReserveCaller, Error> resolve_reserve_caller(ToolDeps& deps, std::string_view action_name)
        {
            if (!deps.own_agent_session_id)
            {
                return std::unexpected(make_invalid_params(
                    "build action=\"" + std::string(action_name) +
                    "\": only an agent session can hold a reserved folder (it is owned by a session id), and the bare operator has none"));
            }
            ReserveCaller caller;
            caller.session_id = *deps.own_agent_session_id;
            auto row = Storage::get_agent_session(deps.db, caller.session_id);
            if (!row)
            {
                return std::unexpected(make_internal_error(row.error().message));
            }
            if (!row->has_value())
            {
                return std::unexpected(make_internal_error(
                    "build action=\"" + std::string(action_name) + "\": no agent_session row for the calling session \"" +
                    caller.session_id + "\" -- should be unreachable"));
            }
            if (!(*row)->working_dir.empty())
            {
                caller.working_dir = kaarne::path_from_utf8((*row)->working_dir);
            }
            {
                const Orchestrator::ReserveOwnerNames names = Orchestrator::reserve_owner_names(deps.db, (*row)->workspace_id, (*row)->repo_id);
                caller.workspace = names.workspace;
                caller.repo = names.repo;
            }
            if (auto backlinks = Storage::list_backlinks(deps.db, "session", caller.session_id); backlinks)
            {
                for (const auto& link : *backlinks)
                {
                    if (link.relation == "spawned" && link.owner_kind == "task")
                    {
                        caller.task_id = link.owner_id;
                        break;
                    }
                }
            }
            return caller;
        }

        // `ttlHours`: absent/null = the kind's default; otherwise a whole number (range-checked by the module).
        [[nodiscard]] std::expected<std::optional<std::int64_t>, Error> parse_reserve_ttl(
            const nlohmann::json& arguments, std::string_view action_name)
        {
            const auto it = arguments.find("ttlHours");
            if (it == arguments.end() || it->is_null())
            {
                return std::optional<std::int64_t>{};
            }
            if (!it->is_number_integer())
            {
                return std::unexpected(make_invalid_params(
                    "build action=\"" + std::string(action_name) + "\": `ttlHours` must be a whole number of hours"));
            }
            return std::optional<std::int64_t>{it->get<std::int64_t>()};
        }

        [[nodiscard]] std::expected<std::optional<std::string>, Error> parse_reserve_string(
            const nlohmann::json& arguments, const char* key, std::string_view action_name)
        {
            const auto it = arguments.find(key);
            if (it == arguments.end() || it->is_null())
            {
                return std::optional<std::string>{};
            }
            if (!it->is_string())
            {
                return std::unexpected(make_invalid_params(
                    "build action=\"" + std::string(action_name) + "\": `" + key + "` must be a string"));
            }
            return std::optional<std::string>{it->get<std::string>()};
        }

        [[nodiscard]] std::expected<nlohmann::json, Error> handle_build_reserve_action(
            ToolDeps& deps, const nlohmann::json& arguments, const CallContext&)
        {
            auto kind_text = parse_reserve_string(arguments, "kind", "reserve");
            if (!kind_text)
            {
                return std::unexpected(std::move(kind_text).error());
            }
            auto label_text = parse_reserve_string(arguments, "label", "reserve");
            if (!label_text)
            {
                return std::unexpected(std::move(label_text).error());
            }
            auto ttl = parse_reserve_ttl(arguments, "reserve");
            if (!ttl)
            {
                return std::unexpected(std::move(ttl).error());
            }
            const auto kind = kind_text->has_value() ? Orchestrator::parse_reserve_kind(**kind_text) : std::nullopt;
            if (!kind)
            {
                return std::unexpected(make_invalid_params("build action=\"reserve\" requires `kind` = \"scratch\" or \"extra-build\""));
            }
            if (!label_text->has_value() || (*label_text)->empty())
            {
                return std::unexpected(make_invalid_params("build action=\"reserve\" requires a non-empty string `label`"));
            }
            auto caller = resolve_reserve_caller(deps, "reserve");
            if (!caller)
            {
                return std::unexpected(std::move(caller).error());
            }
            auto reserved = Orchestrator::reserve_folder(Orchestrator::build_root(),
                Orchestrator::ReserveRequest{.kind = *kind,
                    .session_id = caller->session_id,
                    .session_working_dir = caller->working_dir,
                    .task_id = caller->task_id,
                    .workspace = caller->workspace,
                    .repo = caller->repo,
                    .label = **label_text,
                    .ttl_hours = *ttl});
            if (!reserved)
            {
                return std::unexpected(make_invalid_params("build action=\"reserve\": " + reserved.error()));
            }
            const std::string path_text = kaarne::utf8_string(reserved->path);
            return tool_result(
                std::string(reserved->created ? "reserved " : "already reserved ") + std::string(Orchestrator::reserve_kind_name(*kind)) +
                    " folder " + path_text + " for session " + caller->session_id + " (keepUntil " + reserved->keep_until + ")\n",
                nlohmann::json{
                    {"path", path_text},
                    {"kind", std::string(Orchestrator::reserve_kind_name(*kind))},
                    {"label", reserved->label},
                    {"ownerSessionId", reserved->owner_session_id},
                    {"created", reserved->created},
                    {"keepUntil", reserved->keep_until},
                    {"ttlHours", reserved->ttl_hours},
                    {"ttlClamped", reserved->ttl_clamped},
                    {"madeBy", reserved->made_by},
                    {"manifest", reserved->manifest_outcome},
                });
        }

        [[nodiscard]] std::expected<nlohmann::json, Error> handle_build_renew_action(
            ToolDeps& deps, const nlohmann::json& arguments, const CallContext&)
        {
            auto kind_text = parse_reserve_string(arguments, "kind", "renew");
            if (!kind_text)
            {
                return std::unexpected(std::move(kind_text).error());
            }
            auto label_text = parse_reserve_string(arguments, "label", "renew");
            if (!label_text)
            {
                return std::unexpected(std::move(label_text).error());
            }
            auto path_text = parse_reserve_string(arguments, "path", "renew");
            if (!path_text)
            {
                return std::unexpected(std::move(path_text).error());
            }
            auto ttl = parse_reserve_ttl(arguments, "renew");
            if (!ttl)
            {
                return std::unexpected(std::move(ttl).error());
            }
            Orchestrator::RenewRequest request;
            request.ttl_hours = *ttl;
            if (path_text->has_value() && !(*path_text)->empty())
            {
                request.path = kaarne::path_from_utf8(**path_text);
            }
            else
            {
                if (kind_text->has_value())
                {
                    request.kind = Orchestrator::parse_reserve_kind(**kind_text);
                }
                if (!request.kind || !label_text->has_value() || (*label_text)->empty())
                {
                    return std::unexpected(make_invalid_params(
                        "build action=\"renew\" requires `path` (as reserve returned it), or `kind` (\"scratch\"|\"extra-build\") and `label`"));
                }
                request.label = **label_text;
            }
            auto caller = resolve_reserve_caller(deps, "renew");
            if (!caller)
            {
                return std::unexpected(std::move(caller).error());
            }
            request.session_id = caller->session_id;
            auto renewed = Orchestrator::renew_folder(Orchestrator::build_root(), request);
            if (!renewed)
            {
                return std::unexpected(make_invalid_params("build action=\"renew\": " + renewed.error()));
            }
            const std::string folder_text = kaarne::utf8_string(renewed->path);
            return tool_result(
                std::string(renewed->extended ? "renewed " : "kept (already later) ") + folder_text + ": keepUntil " + renewed->keep_until + "\n",
                nlohmann::json{
                    {"path", folder_text},
                    {"kind", std::string(Orchestrator::reserve_kind_name(renewed->kind))},
                    {"label", renewed->label},
                    {"extended", renewed->extended},
                    {"previousKeepUntil",
                        renewed->previous_keep_until.empty() ? nlohmann::json(nullptr) : nlohmann::json(renewed->previous_keep_until)},
                    {"keepUntil", renewed->keep_until},
                    {"ttlHours", renewed->ttl_hours},
                    {"ttlClamped", renewed->ttl_clamped},
                });
        }
    } // namespace

    void register_build_tools(std::vector<Server::Tool>& tools)
    {
        std::vector<Server::ToolAction> build_actions{
            Server::ToolAction{
                .name = "configure", .min_role = Storage::Role::Contributor,
                .handler = [](ToolDeps& deps, const nlohmann::json& arguments, const CallContext& context) {
                    return handle_build_run_action(deps, arguments, context, "configure");
                }},
            Server::ToolAction{
                .name = "build", .min_role = Storage::Role::Contributor,
                .handler = [](ToolDeps& deps, const nlohmann::json& arguments, const CallContext& context) {
                    return handle_build_run_action(deps, arguments, context, "build");
                }},
            Server::ToolAction{
                .name = "test", .min_role = Storage::Role::Contributor,
                .handler = [](ToolDeps& deps, const nlohmann::json& arguments, const CallContext& context) {
                    return handle_build_run_action(deps, arguments, context, "test");
                }},
            Server::ToolAction{
                .name = "all", .min_role = Storage::Role::Contributor,
                .handler = [](ToolDeps& deps, const nlohmann::json& arguments, const CallContext& context) {
                    return handle_build_run_action(deps, arguments, context, "all");
                }},
            Server::ToolAction{
                .name = "webtest", .min_role = Storage::Role::Contributor,
                .handler = [](ToolDeps& deps, const nlohmann::json& arguments, const CallContext& context) {
                    return handle_build_run_action(deps, arguments, context, "webtest");
                }},
            Server::ToolAction{.name = "status", .handler = handle_build_status_action},
            Server::ToolAction{.name = "wait", .handler = handle_build_wait_action},
            Server::ToolAction{.name = "cancel", .min_role = Storage::Role::Contributor, .handler = handle_build_cancel_action},
            Server::ToolAction{.name = "attest", .min_role = Storage::Role::Contributor, .handler = handle_build_attest_action},
            Server::ToolAction{.name = "reserve", .min_role = Storage::Role::Contributor, .handler = handle_build_reserve_action},
            Server::ToolAction{.name = "renew", .min_role = Storage::Role::Contributor, .handler = handle_build_renew_action},
        };

        tools.push_back(Server::Tool{
            .name = "build",
            .description =
                "Kaarne's build tool — spawns the calling session's own worktree's generated kaarne-build.bat/.sh "
                "(never re-derives the build recipe itself) and records the run, dispatched by `action`. "
                "action=\"configure\"|\"build\"|\"test\"|\"all\": each runs the matching kaarne-build.bat/.sh mode; "
                "`targets` (array of strings) narrows a build/all run to specific ninja targets, ignored otherwise; "
                "returns a `jobId` immediately — pass `wait` (integer seconds, up to 1500) to long-poll the SAME "
                "call for the job's terminal status instead of a separate action=\"status\" round-trip. WORKING "
                "DIRECTORY: an agent session always builds its OWN worktree (agent_session.working_dir) — "
                "`workingDir` is not read at all for a session-owning caller; the bare operator (stdio, no owning "
                "session) must pass `workingDir` explicitly. The primary checkout (KAARNE_PROJECT_ROOT, or any path "
                "under it) is refused for every caller, agent or operator, unless the calling session's own roster "
                "profile has agent_profile.can_build_primary_checkout=true (default false, an admin opt-in) — this "
                "tool never builds the one checkout an operator's IDE actually opens for any caller lacking that "
                "flag. QUEUEING: a `test` job waits for another `test` job on the SAME "
                "repo to finish (test_concurrency, default 1 — one full suite at a time); configure/build/all jobs "
                "share a separate build_concurrency (default 2) — the two never queue behind each other, and a "
                "different repo's jobs never queue behind either. `queuePosition` on the response is 0 once running "
                "(or any other terminal status), or a 1-based FIFO position while still queued — for a top-level `test`/`all` job it is the "
                "MACHINE-WIDE gate position (1 = head, `youAreNext` true; `slotPosition` keeps the per-process "
                "scheduler position). ONE MACHINE-WIDE GATE: "
                "a top-level `test` or `all` job also takes the SAME gate-lock directory the manual gate protocol uses "
                "(KAARNE_GATE_LOCK_DIR > config.json gate_lock_dir > <build root>/.gate-lock, e.g. C:/Projects/ws/build/.gate-lock) "
                "before it spawns anything, writing owner.txt \"daemon job <jobId> session <sid> <utc> pid=<child pid>\" "
                "(a manual runner sees LOCK-BUSY naming the job) and removing it when the job (and any gate reruns) ends; "
                "while anyone else holds it the job stays `queued` and `queueReason` says who. FIFO TICKETS: every "
                "waiter (a job in ANY kaarne.exe, a bare operator, a manual `kaarne.exe gate take`) holds a ticket in "
                "<gate dir>.queue/ keyed by its queuedAt; only the lowest live ticket (the head) may take the lock, "
                "re-checking every 0.5 s, non-heads every 1 s; a ticket whose holder process is gone is dropped; "
                "a raw manual mkdir holder is still respected until its own rm -rf "
                "(\"manual gate lock held by <owner.txt>\"). LIVE OUTPUT: with `tail: true` every status/wait/run response carries "
                "`lastLines` (the job log's last <= 40 lines, <= 8 KiB, read live while the job runs; also appended to the "
                "text) and `lastLinesTruncated`; every response (compact or not) carries `logSize` and `queueReason` (null unless queued for a known reason). "
                "BUILD ETIQUETTE: a `build`/`test`/`all` job never refuses when "
                "the machine is busy — it queues, same as a gate-lock wait, re-checked every 30 s: a `build` (or the "
                "build phase of `all`) waits while >= 2 ninja.exe run machine-wide; a `test` (or the test phase of "
                "`all`) waits while a kaarne_tests.exe is already running anywhere on the machine (independent of, and "
                "checked BEFORE, the gate-lock wait above); `queueReason` on the row/status response names exactly "
                "which condition blocked it (\"BUILD ETIQUETTE: <n> ninja.exe running machine-wide (>= 2)\" / "
                "\"BUILD ETIQUETTE: kaarne_tests.exe already running (pid <p>)\"). The browser bucket: a "
                "`webtest scope=\"browser\"` job, once it holds its bucket slot, stays queued while a kaarne_tests.exe runs "
                "anywhere on the machine (a gate's concurrent or exclusive phase, a scoped run), re-checked every 30 s, "
                "queueReason \"BUILD ETIQUETTE: browser webtest waits -- kaarne_tests.exe already running (pid <p>)\"; ONE-WAY: a "
                "running browser job never holds back a gate, and a plain webtest never waits. CANARY: a top-level job records the "
                "mtime+sha256 of four files (CMakeUserPresets.json, kaarne-build.bat, kaarne-build.sh, "
                "<cache_root>/bin/sccache.exe) right before it spawns and again once it exits; any of the four "
                "changing underneath it (a concurrent re-provision, a cache-backend switch, an edited launcher) fails "
                "the job (`status`=\"failed\", the response's `summary.reason`=\"canary\") even on a clean exit code, "
                "naming the changed file both on the row (`canary.file`) and as a line in the job's own log. "
                "action=\"webtest\": runs the profile's `webTest.command` (.kaarne/build.json; today `node --test "
                "--test-reporter=spec \"web/**/*.test.mjs\"`) on your own worktree in seconds — NO gate lock, ticket, etiquette wait, "
                "launcher, canary or test scratch environment, and its own concurrency class (KAARNE_WEB_TEST_CONCURRENCY > "
                "config.json web_test_concurrency > 2, MACHINE-WIDE: one constant scheduler bucket plus `web-slot-N` files beside the gate "
                "lock dir, also taken by the web phase of test/all/scoped jobs; `build action=status` lists the held ones as "
                "`machine.webSlots`), so it starts while every test/build slot is taken. A profile without a "
                "`webTest` block is refused (invalid_params). Node is probed first: missing or older than `minNodeMajor` (21) fails "
                "the job (`summary.reason` \"node-missing\" / \"node-too-old\", `summary.nodeVersion`, no verdict). The `verdict` comes "
                "from the reporter's totals: green = exit 0, tests > 0, fail 0, cancelled 0; any other parsed run red; no totals "
                "inconclusive; no rerun chain. The result's `summary` carries `webSummary{tests,pass,fail,cancelled,skipped,todo}`, "
                "`totalsLines`, `failingTests[]` and a bounded `failureExcerpt`. Past `webTest.timeoutSec` (300) its own process tree "
                "is killed by recorded pid and the job fails with `summary.reason` \"timeout\". WEB ATTESTATION: a green "
                "top-level webtest job with an owning session, whose worktree HEAD did not move, and whose change from the primary "
                "checkout's HEAD (KAARNE_PROJECT_ROOT) to the job's headSha is WEB-ONLY records a gate attestation with scope \"web\" "
                "(base_sha = that primary HEAD) -- web-only: the tip is a strict ancestor, the diff is non-empty, every changed path is "
                "under the TIP's own webTest.paths and no webTest.exclude entry, no symlink/submodule entry; any git error is not "
                "web-only. `summary.attestation` says \"attested <id> (scope web, base <sha>)\" or \"skipped: <reason>\" (e.g. \"not "
                "web-only (src/... and 3 more) -- a full gate is required\"). A web row never satisfies the full-gate check "
                "(check_gate_attestation); the job's status/verdict are never changed by it. WEB MERGE: a Verifier's "
                "ff-only merge of exactly that sha into the primary checkout (git action=merge, or the kaarne-guard-git hook) is "
                "admitted on its OWN web row only while the merge onto the primary's HEAD at merge time is still web-only (re-checked "
                "then, git outside the dispatch lock, bounded; any doubt refuses); a full row works exactly as before; a done report "
                "whose mergedTip is backed by a web row stands (scope shown on orchestrator get's gateAttestations). "
                "ONE FILE / A NAME PATTERN: action=\"webtest\" (default scope) takes an optional `file` (ONE test file, "
                "relative to the worktree root, e.g. \"web/foo.test.mjs\"; an absolute path only when it lies inside the worktree; it must "
                "exist, lie under the profile's webTest.paths and no webTest.exclude entry; no glob, no `..`, no space or shell character) "
                "and/or `pattern` (a node --test-name-pattern: letters, digits, space and `_ - . , : / + @ # *`, at most 200 characters, "
                "not starting with `-`), refused with invalid_params otherwise, before any row exists. It is the SAME recorded job (same "
                "timeoutSec, per-process / per-job memory limit, process-tree record, log, cancel) running the profile's own `node --test ...` "
                "line with its glob replaced by the file and `--test-name-pattern=<pattern>` as arguments (an argument list, never a shell "
                "string; a profile line that is not `node --test` with only glob positionals refuses). The verdict is green only for a parsed "
                "run with tests > 0, and for a partial run also with at least one NAMED test passed (node counts a file whose tests all missed the "
                "pattern as one passing test: that is red, `summary.partialMatchedNothing`); a partial run NEVER records a web attestation "
                "(`summary.attestation` \"not applicable: a partial run ...\"); `summary` adds `partial` (true), `file` and `pattern` (null "
                "when not given), and the row's targets are [\"file=<path>\", \"pattern=<text>\"]. Neither applies with scope=\"browser\". "
                "BROWSER SCOPE: action=\"webtest\" with `scope`=\"browser\" (default \"web\") runs the profile's "
                "`webTest.browser.command` instead (e.g. `node --test \"web/browser/**/*.browser.mjs\"`; refused, no row, without that "
                "block), under `webTest.browser.timeoutSec` (600). Optional `repeat` (integer, browser scope only) is clamped to "
                "1..`maxRepeat` (10) and exported to the command as REPEAT. Optional `all` (boolean, browser scope only): exports KAARNE_BROWSER_ALL=1, "
                "so the default command (web/tools/browserTouched.mjs) runs every scenario instead of only the *.browser.mjs files the branch "
                "touched since the merge-base with the primary tip (a shared helper or any other web/ change already selects all); "
                "`summary.all` echoes it. KAARNE_SHOT_DIR is always exported: `<log dir>/<jobId>-"
                "screenshots`, beside the job's log. Class Web but its own per-repo bucket with capacity 1 (one headless browser at a "
                "time; a plain webtest still starts). Same totals parser and verdict; `summary` adds `scope`, `repeat` (null when not "
                "given), `screenshotDir`, `scenarios[{name,pass,fail,skipped}]` (one row per distinct top-level scenario, first-seen order, at most 1000), `scenariosTotal` (distinct scenarios seen), `scenariosTruncated` (true when rows were left out; then `scenariosOmitted` and `scenariosOmittedFailing` count them -- never a silent drop) and the footprint: "
                "`peakBrowserProcesses` = the most node/msedge/chrome/chromium processes (image basename, "
                "\".exe\" optional) seen at once in the job's own recorded process tree (its Job Object), sampled every 2 s, "
                "`peakTreeProcesses` = the most tree members of any image, `footprintSamples` (all 0 when never sampled; a plain "
                "webtest's `peakBrowserProcesses` is null). The browser run's whole tree starts at BELOW_NORMAL priority (Windows; "
                "the node probe, a plain webtest and every gate/build keep normal priority). No gate lock and ADVISORY"
                ": never an attestation (`summary.attestation` \"not applicable: ...\"). Nothing passed or failed and a "
                "scenario skipped for \"no browser found\" -> the job fails with `summary.reason` \"browser-missing\", no verdict. "
                "MEMORY LIMIT (Windows): the node run of webtest, webtest scope=browser and the web phase of test/all "
                "runs in a Job Object with a per-process and a whole-tree commit limit (webTest.maxProcessMemoryMb / maxJobMemoryMb, "
                "webTest.browser overrides both; PROVISIONAL defaults 4096 / 16384, browser 4096 / 32768 MB; 0 = none); an "
                "allocation past it fails, the job kills the tree by recorded pid and fails with `summary.reason` \"memory-limit\" "
                "and `summary.memoryLimit` {hit process|job, pid, image, limitMb, peaks}; a limit that cannot be set starts nothing "
                "(reason \"memory-limit-unavailable\"). Never a C++ build, a kaarne_tests tree or an agent session. Every job (and "
                "every phase) records `summary.memory` {supported, peakProcessCommitMb, peakJobCommitMb, limitProcessMb, limitJobMb} "
                "from its own Job Object; POSIX measures and limits nothing ({supported:false}). "
                "TEST SCOPES (docs/build-test-scopes.md): action=\"test\" with `scope`=\"quick\" runs the reviewed "
                "quick set (cases tagged KAARNE_QUICK, concurrent phase only) plus the web phase when a webTest path changed; "
                "`scope`=\"touched\" adds the concurrent cases of the test files the change impacts (test files that #include a "
                "changed header or are its own <stem>_test.cpp; a hub module -- Server, AgentSessionStore, Worktree, Database, Schema, "
                "GateAttestationStore -- or a fan-out over 25 files selects its own test file only), the change being the worktree "
                "against merge-base(HEAD, the primary checkout's HEAD) -- or, with `base`, against that commit -- incl. uncommitted and "
                "untracked files; a directly changed test "
                "file with exclusive cases runs alone with -sf under the gate lock. Neither runs the exclusive phase nor takes the "
                "gate lock for the quick set (a concurrent-phase slot instead), neither queues behind full test jobs (own per-worktree "
                "bucket, capacity 1); against the machine-wide gate queue the quick step is a FIFO reader (it yields to the held lock and to OLDER "
                "tickets only) and the touched-exclusive step takes a PRIORITY ticket (ahead of every waiting full gate, still behind the "
                "holder, still drained); a FULL gate's concurrent phase is the same FIFO reader (its own phase=concurrent ticket while it "
                "waits for its slot; status reads phase concurrent-queued + a queueReason from any kaarne.exe). NO BINARY, NO "
                "QUEUE: a `test` job (any scope) whose worktree lacks the profile's test binary (build/kaarne_tests.exe) "
                "fails at once, before any slot or ticket -- summary.reason \"test-binary-missing\" (build first), no verdict, no rerun; OLD PRESET: a `configure`/`build`/`all` job is refused (invalid_params) in a linked worktree whose .kaarne/build.json names the central-build preset under an older prefix (\"rebase or re-create this worktree\") -- each step reports queueWaitSec vs runSec in its phases[] record (top-level; summary.phases[] only with tail:true) (totals summary.queueWaitSec/runSec; "
                "docs/build-test-scopes.md section 1b), and NEITHER EVER RECORDS scope=\"full\" (only a full `build action=test` job does). LANE "
                "ATTESTATION: `base` (a sha/ref the worktree can resolve "
                "-- a lane Verifier passes the lane tip) is the commit the touched set is computed from; a scoped job given a `base` "
                "that ends GREEN (web + quick + touched-exclusive steps all green, HEAD unmoved) records ONE gate_attestation "
                "scope=\"lane\" row (source build_job, base_sha = the resolved base, cases_total = the light job's count, never part of "
                "the full count watermark) plus the same 'gated' change row (base = the lane tip) a full attestation writes; a scoped "
                "job WITHOUT `base` records nothing (`summary.attestation` \"skipped: no base ...\"). A lane row admits a merge into a "
                "kaarne/lane-* branch, never main. `build action=attest` cannot write one and refuses a light job's log as a filtered "
                "run. `base` without a scope, or on another action -> invalid params; an unresolvable `base` -> invalid params, no "
                "row. The row's targets are [\"scope=quick\"|\"scope=touched\"(,\"base=<sha>\")] and `scope` is on every test row "
                "(\"full\"|\"quick\"|\"touched\"); `summary` adds `selection` (diff base, per-path rule, impacted/exclusive test "
                "files). `targets` with a scope, a scope on any other action, or an unknown value -> invalid params. "
                "CASE SELECTION (G1, docs/build-test-scopes.md section 1c): `scope`=\"cases\" with `cases`=<doctest -tc pattern list, e.g. "
                "\"pg driver*,pg cluster*\"> [and `repeat`=1..3 rounds] runs exactly the cases the pattern names -- quick AND exclusive -- "
                "under the machine-wide gate lock (one row/log; the first non-green round stops; verdict green only if every round "
                "printed a summary with 0 failed and >0 cases, a pattern matching nothing is inconclusive; never an attestation; a "
                "space in the pattern is sent as `?`). `cases` is required with scope=cases and refused otherwise (empty, leading '-', "
                "control characters, a double quote or wildcards-only such as `*` are refused too); `targets`/`base` are refused with it; "
                "the row's targets are [\"scope=cases\",\"cases=<pattern>\"(,\"repeat=<n>\")]. "
                "action=\"status\": "
                "with NO `jobId` (absent or null): the machine-wide state above, not one job — "
                "`{machine: {kaarneTests: [{pid, sessionId?, startedAt}], ninja: <n>, "
                "commitFreeBytes / commitLimitBytes (the machine's commit headroom and limit; null where the platform does not report it -- POSIX), "
                "gateLock: {held, owner, ageSec, pidAlive}, queued: [{jobId, sessionId, action, workingDir, "
                "queuePosition, queueReason, etaSec, gate, ticket, kind, owner, youAreNext}], etaSec}}` — sourced from the SAME process tracker/gate-lock "
                "state every run action and queueReason above already consult, so this always agrees with why any "
                "given job is still queued. The top-level `etaSec` is a coarse, non-authoritative \"roughly how "
                "long before the next re-check\" figure, never a promise. Each QUEUED job's own `etaSec` is "
                "different and more grounded: seconds, estimated from real build_job HISTORY — the median "
                "wall-clock duration of the last completed jobs with matching action+repo (a fixed fallback when "
                "that pair has no history yet) — summed over every job (running or queued ahead of it) that must "
                "clear before this one gets a scheduler slot; still an estimate, not a promise, but grounded in "
                "how long this exact action has actually taken before rather than just \"something is running\". "
                "With `jobId`: "
                "polls an existing job (also accepts `wait`) — status is one of "
                "queued|running|succeeded|failed|cancelled|orphaned|orphaned-alive (the last means the daemon "
                "restarted while this job was running — the process is still genuinely alive and was never "
                "touched, but nothing is reading its output or will ever mark it terminal anymore; treat it as "
                "a dead end for polling purposes); `verdict` is null unless the resolved "
                "BuildProfile carries a `gate` block (Kaarne's own committed `.kaarne/build.json` "
                "does), in which case a `test` job's own job thread parses its output and eventually fills it in "
                "with green|green_after_rerun|red|inconclusive — a REAL rerun chain (one red case reran alone, "
                "then a full rerun) can make this land strictly AFTER `status` "
                "already went terminal, so poll `status` again if `verdict` is still null on a `test` job whose "
                "profile has a gate. The full output is also written to a log file on disk (`logPath` on the response), the last "
                "20 kept per worktree. action=\"cancel\" (`jobId` required): kills the job's own process tree by "
                "its recorded pid ONLY (never by name) — a live handle in this process is killed directly; "
                "otherwise a pid+image-mismatch-guarded fallback is used, and a pid whose image no longer matches "
                "what this job actually spawned is left alone rather than killed. Idempotent — cancelling an "
                "already-terminal job, OR an 'orphaned-alive' one, is a harmless no-op (an orphaned-alive job's "
                "still-live process is deliberately never killed by this tool). action=\"wait\" (`jobId` required; "
                "`until`? \"terminal\" (default) | \"running\" | \"next\" (returns as soon as this queued test/all job is the "
                "head of the machine-wide gate queue — you are next); `timeoutSec`? default 900, max 1500 — "
                "`timeoutSeconds`/`wait` also accepted): the way to wait for a build/test slot instead of polling — "
                "blocks server-side on ANY existing job (yours or another session's) until it is running "
                "(until=\"running\": left the queue; a terminal status also satisfies it) or terminal, the timeout "
                "passes, or a message arrives for the calling session (returns early, same as orchestrator wait). "
                "COMPACT BY DEFAULT: a per-job response no longer carries the log tail. A terminal job answers with its "
                "evidence — `doctestLines` (every `[doctest] test cases:`/`Status:` line of the log, verbatim: for a phased "
                "test job the concurrent, exclusive and combined lines), each phase's wall seconds (`phases[].durationSec`), "
                "`logPath`, and for a build `buildSummary` (the final ninja line) + `errorCount`; a job that did NOT come out "
                "clean (failed/cancelled, verdict red/crashed/failed/inconclusive, exit != 0) also carries `failingTests` and a "
                "bounded `failureExcerpt` (<= 40 lines / 4 KB around the first error), so a red is diagnosable without a second "
                "call. Pass `tail: true` (any per-job return: run actions, status, wait, cancel) for the old full shape — "
                "`lastLines` (the log's last 40 lines, also live while a job runs), `lastLinesTruncated`, `summary.tail`. "
                "Every response carries `reason`: the job's status when `until` was met, \"timeout\" (`timedOut` "
                "true — call wait again), \"message\" (`message`/`messages` carry the text; the job is untouched — "
                "call wait again after handling it), or \"poll\" (no wait requested). `until` and the message "
                "interruption apply to every other `wait` on this tool too (run actions, status, cancel). "
                "NOTIFICATIONS: when a job you started (configure/build/test/all from an agent session) starts "
                "running and when it finishes, your session receives ONE line — \"build job <id> started exit=- "
                "log=<path> | action=<a>\" / \"build job <id> finished exit=<code> log=<path> | action=<a> "
                "status=<s> verdict=<v>\" — which wakes an orchestrator wait (or a build wait on a DIFFERENT job) "
                "with reason=\"message\", or arrives as an ordinary message otherwise; a build wait on that SAME "
                "job consumes it silently (listed under `notifications`) and it is skipped entirely while you are "
                "already waiting on that job. Pass `notify: false` on the run action to opt a job out. "
                "GATE ATTESTATION (REPORT-GATE-4): a Verifier's `git merge --ff-only <ref>` into the primary checkout "
                "is only let through by the kaarne-guard-git hook, and a Verifier's orchestrator(report, outcome=\"done\") "
                "only stands, when THIS session holds a green gate attestation for EXACTLY that commit sha (a rebase "
                "invalidates it). A top-level test/all job that ends succeeded with a 0-failed `[doctest] test cases:` "
                "line records one automatically for the worktree HEAD it ran against. action=\"attest\" (`commit` = your "
                "worktree's HEAD, `gateLog` = absolute path of the log YOUR hand-run full gate wrote, under your own "
                "worktree, build dir, or build_root()/evidence/<taskId>/ for a task you own or worked in) records one "
                "for a manual gate — refused for a commit that isn't your HEAD, a log outside your own dirs (another "
                "session's log, or another task's evidence dir, is not your gate), a log not newer than the commit, a "
                "red or missing doctest line, a filtered run (-tc=/-ts=/-sf= on the log's command echo), or fewer cases "
                "than the highest attested gate among this commit's own ancestors (the error names it). attest stays "
                "DOCTEST-ONLY: a hand-run log proves the C++ suite, never the web suite (the full gate job's `web` phase "
                "below is the only gate path that runs it). REBASED WEB-ONLY: `webJobId` (with `jobId` = your green full-gate "
                "job on the pre-rebase sha, `commit` = your rebased HEAD) attests the rebased sha with scope full + marker "
                "`rebased-web-only` when your green webtest job ran on exactly that sha, the non-web diff is byte-identical and "
                "the tip moved web-only (each refusal names ownership / green / sha / freshness / (a) / (b)). GATE-WEB PHASE: when the profile has a `webTest` "
                "block, a top-level `test` job runs phase `web` (the webtest command, node probe and parser) FIRST, before "
                "`concurrent` -- no gate lock, no ticket, no concurrent slot -- and `all` / an unphased `test` run it before "
                "the suite; `summary.phases[]` lists `web` first (`summary` = node totals as total/passed/failed/skipped, "
                "`webSummary`, `durationSec`) and the job summary gains `webSummary`, `nodeVersion`, `webTotalsLines`. A web "
                "phase that is not green (a failing test, no totals, timeout, Node missing / too old: `summary.reason` "
                "web-red / web-inconclusive / timeout / node-missing / node-too-old) makes the job verdict red: the remaining "
                "phases are recorded skipped with the reason, the gate lock is never taken, no attestation; "
                "`summary.webFailingTests` / `webFailureExcerpt` name the failures. The doctest phases, the combined "
                "`[doctest] test cases:` line and the attestation's case count are unchanged (the web output never enters "
                "them). A profile without `webTest` runs exactly as before. TEST HISTORY: at the end of every test/all/webtest job its "
                "log is parsed into per-case rows (phase, name, file:line, pass/fail/incomplete/skip, seconds; gate reruns too) kept "
                "test_history_retention_days (90) days; action=\"status\" with `fields: [\"cases\"]` adds `cases` (counts + the "
                "fail/incomplete cases; the full list pages via GET /api/build-jobs/<jobId>/cases). CONFIGURATIONS: "
                "action=\"configure\"|\"build\" take `config` (e.g. \"release\"), a named configuration of the repo's `.kaarne/build.json` "
                "`configurations` -- it configures and builds into its own sibling build dir `<central build dir>-<name>` (the "
                "default Debug dir is untouched); test/all/webtest never take it and always run the default configuration. "
                "RESERVE: do not invent scratch or extra-build folders under the build root -- ask the daemon. "
                "action=\"reserve\" (`kind` \"scratch\"|\"extra-build\", `label`, `ttlHours`?) returns `path` = "
                "<build root>/<kind>/<your session slug>-<label>, created, with a manifest (.kaarne-dir.json, madeBy "
                "agent-reserve) naming your session; the same label again returns the same folder (`created` false); the label is "
                "reduced to [a-z0-9._-], at most 40 characters. `keepUntil` (daemon clock; ttlHours default 24 extra-build / 168 "
                "scratch, at most 720) is a floor the reaper honours on top of its own owner-session-terminal rule. "
                "action=\"renew\" (`path`, or `kind` + `label`; `ttlHours`?) moves keepUntil later -- never earlier -- for a folder "
                "whose manifest names you. Every agent also starts with KAARNE_SCRATCH_ROOT and KAARNE_EXTRA_BUILD_ROOT already "
                "reserved for it (label \"default\"). Neither action deletes anything; a hand-made folder is `unmanifested` and "
                "reclaimed last. Roles: configure/build/test/all/cancel/attest/reserve/renew need Contributor, status/wait need Viewer.",
            .input_schema = nlohmann::json{
                {"type", "object"},
                {"properties", nlohmann::json{
                    {"action", nlohmann::json{{"type", "string"}, {"enum", nlohmann::json::array({"configure", "build", "test", "all", "webtest", "status", "wait", "cancel", "attest", "reserve", "renew"})}}},
                    {"kind", nlohmann::json{{"type", "string"}, {"enum", nlohmann::json::array({"scratch", "extra-build"})}}},
                    {"label", nlohmann::json{{"type", "string"}}},
                    {"ttlHours", nlohmann::json{{"type", "integer"}, {"minimum", 1}}},
                    {"path", nlohmann::json{{"type", "string"}}},
                    {"targets", nlohmann::json{{"type", "array"}, {"items", nlohmann::json{{"type", "string"}}}}},
                    {"config", nlohmann::json{{"type", "string"}}},
                    {"scope", nlohmann::json{{"type", "string"}, {"enum", nlohmann::json::array({"web", "browser", "quick", "touched", "cases", "area"})}}},
                    {"cases", nlohmann::json{{"type", "string"}}},
                    {"area", nlohmann::json{{"type", "string"}}},
                    {"depth", nlohmann::json{{"type", "string"}, {"enum", nlohmann::json::array({"quick", "all"})}}},
                    {"base", nlohmann::json{{"type", "string"}}},
                    {"repeat", nlohmann::json{{"type", "integer"}}},
                    {"all", nlohmann::json{{"type", "boolean"}}},
                    {"file", nlohmann::json{{"type", "string"}}},
                    {"pattern", nlohmann::json{{"type", "string"}}},
                    {"wait", nlohmann::json{{"type", "integer"}, {"minimum", 0}, {"maximum", kBuildWaitMaxSeconds}}},
                    {"timeoutSec", nlohmann::json{{"type", "integer"}, {"minimum", 0}, {"maximum", kBuildWaitMaxSeconds}}},
                    {"timeoutSeconds", nlohmann::json{{"type", "integer"}, {"minimum", 0}, {"maximum", kBuildWaitMaxSeconds}}},
                    {"until", nlohmann::json{{"type", "string"}, {"enum", nlohmann::json::array({"terminal", "running", "next"})}}},
                    {"notify", nlohmann::json{{"type", "boolean"}}},
                    {"tail", nlohmann::json{{"type", "boolean"}}},
                    {"workingDir", nlohmann::json{{"type", "string"}}},
                    {"jobId", nlohmann::json{{"type", "string"}}},
                    {"commit", nlohmann::json{{"type", "string"}}},
                    {"gateLog", nlohmann::json{{"type", "string"}}},
                    {"webJobId", nlohmann::json{{"type", "string"}}},
                    {"fields", nlohmann::json{{"type", "array"}, {"items", nlohmann::json{{"type", "string"}, {"enum", nlohmann::json::array({"cases"})}}}}},
                }},
                {"required", nlohmann::json::array({"action"})},
            },
            .handler = Server::make_action_dispatcher("build", build_actions),
            .min_role = Storage::Role::Viewer,
            .actions = std::move(build_actions),
        });
    }

    namespace
    {
        // The job thread's own gate-lock finalisation (GateLockHold::
        // release), run by whoever cancels a job whose thread is not in THIS
        // process (or no longer exists at all). Never on the writer thread:
        // file I/O + OpenProcess only. See ToolsBuild.hpp's cancel_build_job
        // comment and BuildJobRegistry.hpp's release_gate_lock_if_owned_by_
        // dead_job for the ownership rule.
        // `build cancel` of a job whose entry has no
        // live process: wait up to the settle bound (15 s; test seam) for the
        // job thread to close its row; if it does not, close the row
        // cancelled here (read + write in ONE writer job, so a thread that
        // finishes at the same instant is never overwritten) and remove the
        // gate lock if owner.txt still names this job (the owner's host may
        // be alive: the dead-owner rule does not apply to a stalled thread).
        void close_row_of_unresponsive_job(Storage::WriteQueue& write_queue, const std::string& job_id, std::string_view reason)
        {
            // Round 2: a row still 'queued' belongs to a multi-step job thread
            // parked in a slot/lock/etiquette wait. Its cancel path abandons
            // the wait WITHOUT writing the row, so waiting for it would always
            // cost the whole settle bound. The cancel flag is already set
            // (cancel_if_present), so close it now, exactly like TIER 2 closes
            // a queued row: guarded on 'queued' in the same writer job. A
            // thread that left the queue meanwhile finds start_build_job_running
            // refused (it only starts a 'queued' row) or
            // attach_process refused, kills its own child and finishes the row
            // itself; the settle wait below covers that case.
            const auto closed_queued = write_queue
                                           .submit([&](Storage::Database& db) -> std::expected<bool, Error> {
                                               auto row = Storage::get_build_job(db, job_id);
                                               if (!row || !row->has_value() || (*row)->status != "queued")
                                               {
                                                   return false;
                                               }
                                               const std::string summary =
                                                   reason.empty() ? std::string() : row_summary_dump(nlohmann::json{{"reason", std::string(reason)}});
                                               auto finished = Storage::finish_build_job(db, job_id, "cancelled", std::nullopt, summary);
                                               if (!finished)
                                               {
                                                   return std::unexpected(finished.error());
                                               }
                                               return true;
                                           })
                                           .get();
            if (closed_queued.has_value() && *closed_queued)
            {
                return;
            }
            const long long configured = stall_seams().cancel_settle_ms.load();
            const auto bound = configured > 0 ? std::chrono::milliseconds(configured) : std::chrono::milliseconds(15000);
            const auto deadline = std::chrono::steady_clock::now() + bound;
            auto open = [&]() {
                auto row = write_queue.submit([&job_id](Storage::Database& db) { return Storage::get_build_job(db, job_id); }).get();
                return row.has_value() && row->has_value() && ((*row)->status == "queued" || (*row)->status == "running");
            };
            while (open())
            {
                if (std::chrono::steady_clock::now() >= deadline)
                {
                    const nlohmann::json summary{{"reason", reason.empty() ? std::string("cancelled") : std::string(reason)},
                        {"closedBy", "build cancel: the job had no live process and its thread did not close the row within " +
                                std::to_string(bound.count()) + " ms"}};
                    const auto closed = write_queue
                                            .submit([&](Storage::Database& db) -> std::expected<bool, Error> {
                                                auto row = Storage::get_build_job(db, job_id);
                                                if (!row || !row->has_value() || ((*row)->status != "queued" && (*row)->status != "running"))
                                                {
                                                    return false;
                                                }
                                                auto finished = Storage::finish_build_job(db, job_id, "cancelled", std::nullopt, row_summary_dump(summary));
                                                if (!finished)
                                                {
                                                    return std::unexpected(finished.error());
                                                }
                                                return true;
                                            })
                                            .get();
                    const std::filesystem::path gate_dir = Orchestrator::resolve_gate_lock_dir().value;
                    const bool released = !gate_dir.empty() && Orchestrator::release_gate_lock_if_owned(gate_dir, job_id);
                    const std::string line = "build job " + job_id + " cancel: no live process and no close within " + std::to_string(bound.count()) +
                        " ms -- row " + (closed.has_value() && *closed ? "closed cancelled" : "already closed") + ", gate lock " +
                        (released ? "released" : "not held by it");
                    std::cerr << "Kaarne: " << line << std::endl;
                    kaarne::append_server_log_line(line);
                    return;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
            }
        }

        void release_gate_lock_of_hostless_job(const std::string& job_id)
        {
            const std::filesystem::path gate_dir = Orchestrator::resolve_gate_lock_dir().value;
            if (gate_dir.empty())
            {
                return;
            }
            const auto released = Orchestrator::release_gate_lock_if_owned_by_dead_job(gate_dir, job_id);
            if (released != Orchestrator::GateLockJobRelease::NotOwned)
            {
                std::cerr << "Kaarne: build job " << job_id << " cancel: gate lock " << kaarne::utf8_string(gate_dir) << " -> "
                          << Orchestrator::gate_lock_job_release_label(released) << std::endl;
            }
        }

        // Stamps summary.reason onto a row TIER 2 (stop_build_job_by_pid)
        // just closed out -- it writes status='cancelled' with an EMPTY
        // summary. Only that exact shape is touched: a row the job's own
        // thread (in another process) already finished with a real summary
        // is left as that thread wrote it.
        void stamp_hostless_cancel_reason(Storage::WriteQueue& write_queue, const std::string& job_id, std::string_view reason)
        {
            if (reason.empty())
            {
                return;
            }
            const std::string summary = row_summary_dump(nlohmann::json{{"reason", std::string(reason)}}); // Never throws on a bad byte
            auto stamped = write_queue
                               .submit([&](Storage::Database& db) -> std::expected<void, Error> {
                                   auto current = Storage::get_build_job(db, job_id);
                                   if (!current)
                                   {
                                       return std::unexpected(current.error());
                                   }
                                   if (!current->has_value() || (*current)->status != "cancelled" || !(*current)->summary_json.empty())
                                   {
                                       return {};
                                   }
                                   return Storage::finish_build_job(db, job_id, "cancelled", (*current)->exit_code, summary);
                               })
                               .get();
            if (!stamped)
            {
                std::cerr << "Kaarne: build job " << job_id << " cancel: could not record reason \"" << reason << "\": " << stamped.error().message
                          << std::endl;
            }
        }
    } // namespace

    // The build tool's own machine
    // facts as data, for GET /api/build-machine -- the SAME function `build
    // action=status` (no jobId) renders its response from.
    nlohmann::json build_machine_facts_json(ToolDeps& deps)
    {
        return build_machine_status_parts(deps).structured;
    }

    // A job's verdict evidence, from the row alone (no ToolDeps, no db):
    // the doctest lines it recorded (else a scan of its log, terminal rows
    // only), a webtest's totals lines, the phase wall seconds.
    nlohmann::json build_job_verdict_json(const Storage::BuildJobRow& row)
    {
        const bool terminal = is_terminal_build_status(row.status);
        nlohmann::json summary = nlohmann::json::object();
        if (!row.summary_json.empty())
        {
            auto parsed = nlohmann::json::parse(row.summary_json, /*cb=*/nullptr, /*allow_exceptions=*/false);
            if (parsed.is_object())
            {
                summary = std::move(parsed);
            }
        }
        nlohmann::json doctest_lines = nlohmann::json::array();
        nlohmann::json totals_lines = nlohmann::json::array();
        nlohmann::json phases = nlohmann::json::array();
        if (terminal)
        {
            auto recorded = recorded_doctest_lines_from_summary(summary);
            if (!recorded && !row.log_path.empty())
            {
                recorded = scan_compact_log_evidence(kaarne::path_from_utf8(row.log_path), /*want_excerpt=*/false).doctest_lines;
            }
            for (const auto& line : recorded.value_or(std::vector<std::string>{}))
            {
                doctest_lines.push_back(line);
            }
            if (const auto it = summary.find("totalsLines"); it != summary.end() && it->is_array())
            {
                for (const auto& line : *it)
                {
                    if (line.is_string() && totals_lines.size() < kCompactDoctestLinesMax)
                    {
                        totals_lines.push_back(cap_log_line(sanitize_utf8_lossy(line.get<std::string>()), kCompactLineBytes));
                    }
                }
            }
            if (const auto it = summary.find("phases"); it != summary.end() && it->is_array())
            {
                for (const auto& record : *it)
                {
                    if (record.is_object() && record.contains("durationSec") && record.at("durationSec").is_number())
                    {
                        phases.push_back(nlohmann::json{{"name", record.value("name", std::string("?"))},
                            {"status", record.value("status", std::string("?"))}, {"durationSec", record.at("durationSec")}});
                    }
                }
            }
        }
        nlohmann::json web_summary = nullptr;
        if (const auto it = summary.find("webSummary"); it != summary.end() && it->is_object())
        {
            web_summary = *it;
        }
        return nlohmann::json{
            {"jobId", row.job_id},
            {"action", row.action},
            {"status", row.status},
            {"terminal", terminal},
            {"verdict", row.verdict.empty() ? nlohmann::json(nullptr) : nlohmann::json(row.verdict)},
            {"exitCode", row.exit_code.has_value() ? nlohmann::json(*row.exit_code) : nlohmann::json(nullptr)},
            {"doctestLines", std::move(doctest_lines)},
            {"totalsLines", std::move(totals_lines)},
            {"webSummary", std::move(web_summary)},
            {"phases", std::move(phases)},
        };
    }

    // The two-tier cancel discipline this
    // whole task exists to implement, in one place: TIER 1, the live
    // handle (Orchestrator::BuildJobRegistry::cancel_if_present) — only
    // ever reachable when THIS process is the same one whose background
    // std::jthread (run_build_job_in_background, above) is still actually
    // running the job, which is the overwhelmingly common case (kaarned
    // didn't restart mid-job). TIER 2, Storage::stop_build_job_by_pid —
    // the pid+image-guarded fallback for when it isn't (a prior kaarned
    // lifetime spawned this job, or a 'queued' row with no process at
    // all yet). NEVER a third tier, and never anything that kills by
    // name — see stop_build_job_by_pid's own header comment
    // (BuildJobStore.hpp) for the pid-reuse guard both tiers ultimately
    // rest on (tier 1 rests on it via AgentProcess::kill()'s own
    // kill_descendant_tree call, tier 2 implements it directly).
    //
    // Idempotent by construction: an already-terminal job has no live
    // registry entry (unregister_job already ran) AND fails Storage::
    // stop_build_job_by_pid's own "must be queued|running" guard — both
    // tiers agreeing "nothing to do" is folded into a plain success here,
    // not surfaced as an error, so this is safe for cancel_build_jobs_for_
    // session below to call blindly for every row a caller believes is
    // still active without first re-checking for a race.
    std::expected<void, Error> cancel_build_job(Storage::WriteQueue& write_queue, const std::string& job_id, std::string_view reason)
    {
        auto row = write_queue.submit([&job_id](Storage::Database& db) { return Storage::get_build_job(db, job_id); }).get();
        if (!row)
        {
            return std::unexpected(row.error());
        }
        if (!row->has_value())
        {
            return std::unexpected(Error{.code = 0, .message = "build action=\"cancel\": unknown jobId \"" + job_id + "\""});
        }
        if ((*row)->status != "queued" && (*row)->status != "running")
        {
            // Already terminal — see this function's own header comment
            // above on why this is a success, not an error.
            // a terminal row can still have left its gate lock behind (its
            // host died before GateLockHold::release ran, and an earlier
            // TIER 2 cancel closed the row without releasing it) -- the
            // dead-owner rule makes this safe to retry on every cancel.
            release_gate_lock_of_hostless_job(job_id);
            return {};
        }

        // A
        // still-'queued' row was never spawned, so neither cancel tier
        // below has a live process or a meaningful pid to act on for it
        // (TIER 1 has no registry entry yet; TIER 2's own os_pid-null
        // branch just marks the row cancelled directly). What actually
        // matters at THIS stage is stopping BuildJobScheduler from ever
        // handing it a slot — removed here, BEFORE either tier, so "a
        // cancelled queued job never runs" holds even if this call races
        // a concurrent release_slot elsewhere (remove_from_queue's own
        // false return is exactly that race, already tolerated: the job
        // was already dequeued and started, and TIER 1/2 below take over
        // from there like any other running job).
        if ((*row)->status == "queued")
        {
            Orchestrator::BuildJobScheduler::instance().remove_from_queue(
                job_class_for_action((*row)->action), scheduler_key_for_row(**row), job_id);
            // A queued test|all job may already hold its
            // scheduler slot and be WAITING for the machine-wide gate lock
            // (wait_for_gate_lock): wake it so it abandons promptly and never
            // spawns. The row itself is closed out by TIER 2 below (os_pid is
            // still null -> 'cancelled'); the waiter, on waking, sees either
            // its cancelled flag or the row no longer 'queued'. A waiter in a
            // DIFFERENT process (a nested session's kaarne.exe) is not reachable
            // from here -- it notices the DB row on its next re-check tick.
            (void)Orchestrator::BuildJobRegistry::instance().cancel_gate_waiter(job_id);
        }

        // TIER 1 — deliberately OUTSIDE the write_queue job above: this
        // must never run on the writer thread (the standing rule this
        // whole codebase follows: a writer job must never touch anything
        // that can block on OS process state) and BuildJobRegistry has no
        // Storage dependency of its own to begin with.
        if (Orchestrator::BuildJobRegistry::instance().cancel_if_present(job_id, reason))
        {
            // The job's own thread is live in THIS process: it observes the
            // exit, finishes the row (summary.reason = `reason`) and releases
            // its own gate lock on its normal return path.
            if (Orchestrator::BuildJobRegistry::instance().has_live_process(job_id))
            {
                return {};
            }
            // No live child: only the job thread's own
            // next poll of the cancel flag can close the row, and a thread
            // past every such poll (stalled before its finishing write) never
            // does. Give it the settle bound; then close the row here and
            // give back the gate lock if it still names this job.
            close_row_of_unresponsive_job(write_queue, job_id, reason);
            return {};
        }

        // TIER 2 — no live handle in this process. Best-effort against
        // the same "already went terminal between the read above and
        // here" race stop_build_job_by_pid's own guard already refuses
        // gracefully for (a race, not a bug) — never surfaced as a hard
        // error here beyond what that function itself decides.
        auto stopped = write_queue.submit([&job_id](Storage::Database& db) { return Storage::stop_build_job_by_pid(db, job_id); }).get();
        if (!stopped)
        {
            // Refused (pid reused / identity unprovable) or raced terminal:
            // the row was not closed by THIS call. The lock rule is still
            // safe (it needs the owner's pid dead), so try it anyway.
            release_gate_lock_of_hostless_job(job_id);
            return stopped;
        }
        // The row is 'cancelled' now; do what the (absent) job thread
        // would have done after it: record why, and give the machine-wide
        // gate lock back if this job still holds it with nobody alive
        // behind it. No notification -- the thread that would send it is
        // not here, and a session-lifecycle cancel has nobody to tell.
        stamp_hostless_cancel_reason(write_queue, job_id, reason);
        release_gate_lock_of_hostless_job(job_id);
        return {};
    }

    void cancel_build_jobs_for_session(Storage::WriteQueue& write_queue, const std::string& session_id, std::string_view reason)
    {
        auto jobs = write_queue.submit([&session_id](Storage::Database& db) { return Storage::list_active_build_jobs_for_session(db, session_id); }).get();
        if (!jobs)
        {
            // Same std::cerr tier as run_build_job_in_background's own
            // origin-task-note-failure log above (this file) -- a
            // best-effort session-lifecycle hook, never something a
            // caller's own stop/reap path should fail over.
            std::cerr << "Kaarne: cancel_build_jobs_for_session query failed for session " << session_id << ": " << jobs.error().message
                      << std::endl;
            return;
        }
        for (const auto& job : *jobs)
        {
            if (auto cancelled = cancel_build_job(write_queue, job.job_id, reason); !cancelled)
            {
                std::cerr << "Kaarne: cancel_build_jobs_for_session failed to cancel job " << job.job_id << " (session " << session_id
                          << "): " << cancelled.error().message << std::endl;
            }
        }
    }

    void reconcile_queued_build_jobs_at_startup(Storage::WriteQueue& write_queue)
    {
        // stale gate-lock reconcile, BEFORE any test job is
        // re-enqueued below (see the header comment). Both halves of the
        // manual stale rule; a live pid / a running kaarne_tests.exe / a
        // missing or pid-less owner.txt younger than 60 s
        // (older is reclaimed, the next job's log says so) leave it as it is.
        const std::filesystem::path gate_lock_dir = Orchestrator::resolve_gate_lock_dir().value;
        if (const auto stale = Orchestrator::reclaim_stale_gate_lock(gate_lock_dir, Orchestrator::gate_lock_test_image_name()); stale != Orchestrator::GateLockStaleCheck::Absent)
        {
            std::cerr << "Kaarne: startup gate-lock reconcile " << kaarne::utf8_string(gate_lock_dir) << ": " << Orchestrator::gate_lock_stale_check_label(stale)
                      << std::endl;
        }

        auto rows = write_queue.submit([](Storage::Database& db) { return Storage::list_queued_build_jobs(db); }).get();
        if (!rows)
        {
            // Best-effort, same tier as cancel_build_jobs_for_session's
            // own query-failure log above -- a startup reconcile pass, not
            // a reason to fail daemon startup itself (Server.cpp's own
            // caller already treats every OTHER reconcile pass this way).
            std::cerr << "Kaarne: reconcile_queued_build_jobs_at_startup: " << rows.error().message << std::endl;
            return;
        }
        for (const auto& row : *rows)
        {
            // Rebuild `targets` from the row's own targets_json -- the
            // same parse build_job_row_json's own `targets` field uses
            // above, duplicated rather than shared (this file's own small-
            // helper convention) since that one returns a display JSON
            // array, not a std::vector<std::string> a fresh
            // BuildJobSpawnContext needs.
            std::vector<std::string> targets;
            if (!row.targets_json.empty())
            {
                auto parsed = nlohmann::json::parse(row.targets_json, /*cb=*/nullptr, /*allow_exceptions=*/false);
                if (parsed.is_array())
                {
                    for (const auto& target : parsed)
                    {
                        if (target.is_string())
                        {
                            targets.push_back(target.get<std::string>());
                        }
                    }
                }
            }

            // A "storage=<backend>" entry is the job's
            // recorded storage config, never a ninja target: restored onto the
            // context, stripped from `targets`. Postgres re-reads the owner's
            // test_pg_root (per job, as at the spawn site); a root that is now
            // unset or incomplete is logged and left as read -- the job then
            // cannot print a postgres banner, so its verdict can never be green.
            BuildStorage::Selection storage_selection;
            if (const auto backend = BuildStorage::backend_from_targets(targets); backend.has_value())
            {
                storage_selection.backend = *backend;
                storage_selection.overridden = true;
                if (storage_selection.postgres())
                {
                    auto root = write_queue.submit([](Storage::Database& db) { return Storage::get_instance_test_pg_root(db); }).get();
                    storage_selection.pg_root = root ? *root : std::string{};
#if KAARNE_ENABLE_DEBUG_TOOLS
                    if (const auto refusal = BuildStorage::pg_root_refusal(storage_selection.pg_root))
                    {
                        std::cerr << "Kaarne: reconcile_queued_build_jobs_at_startup: job " << row.job_id << ": " << *refusal << std::endl;
                    }
#endif // refusal text exists only in a debug-tools build
                }
            }
            targets = BuildStorage::strip_targets(std::move(targets));
            // A "config=<name>" entry is the job's recorded build configuration, never a ninja target.
            const std::string build_config = build_config_from_targets(targets);
            std::erase_if(targets, [](const std::string& target) { return target.starts_with(kBuildConfigTargetPrefix); });

            const std::filesystem::path working_path = kaarne::path_from_utf8(row.working_dir);
            const std::filesystem::path launcher_path = working_path / Platform::build_launcher_file_name(); // .bat (cmd.exe) | .sh (/bin/sh)
            const Orchestrator::BuildJobClass job_class = job_class_for_action(row.action);
            const std::string scheduler_key = scheduler_key_for_row(row);

            BuildJobSpawnContext spawn_ctx{
                .job_id = row.job_id,
                .working_dir = working_path,
                .launcher_path = launcher_path,
                .action = row.action,
                .targets = targets,
                .origin_kind = row.origin_kind,
                .origin_id = row.origin_id,
                .job_class = job_class,
                .scheduler_key = scheduler_key,
                .session_id = row.session_id,
                .repo_id = row.repo_id,
                .system = row.system,
                .head_sha = row.head_sha,
            };
            // A surviving 'queued' row carries no attempt_of
            // (rerun children are created and run inline, never queued).
            if (build_job_takes_gate_lock(row.action, row.attempt_of))
            {
                spawn_ctx.gate_lock_dir = gate_lock_dir;
            }
            if (row.action == "webtest" || row.action == "test" || row.action == "all")
            {
                spawn_ctx.web_slot_gate_dir = gate_lock_dir;
            }
            // A 'queued' row surviving a daemon restart
            // still deserves a real verdict once it finally runs; no
            // `deps`/dispatch_mutex_ exists at this startup call site at
            // all (Server.cpp's own caller comment on list_queued_build_
            // jobs above), so a plain, unbounded resolve_build_profile is
            // fine here — this is a one-time startup pass, never a
            // per-request hot path the way handle_build_run_action's own
            // bounded resolve is.
            // A queued desktop-target build / opted-in `all` re-derives its
            // launcher step from the profile (the row carries targets and action only).
            if (row.action == "build" && targets.size() == 1 && targets.front() == "desktop")
            {
                if (kaarne::Build::resolve_build_profile(working_path).desktop.has_value())
                {
                    spawn_ctx.desktop_step = BuildDesktopStep::Target;
                }
            }
            if (row.action == "test" || row.action == "all")
            {
                const auto profile = kaarne::Build::resolve_build_profile(working_path);
                if (row.action == "all" && profile.desktop.has_value() && profile.desktop->inAll)
                {
                    spawn_ctx.desktop_step = BuildDesktopStep::AfterAll;
                }
                if (row.action == "test" && profile.gate.has_value())
                {
                    spawn_ctx.gate = profile.gate;
                    spawn_ctx.resolved_test_command = profile.test;
                }
                // The gate's web phase, as at the spawn site.
                if (profile.webTest.has_value() && !profile.webTest->command.empty())
                {
                    spawn_ctx.web_test = profile.webTest;
                    spawn_ctx.web_test_env.assign(profile.env.begin(), profile.env.end());
                }
                // The conditional desktop phase, as at the spawn site.
                if (profile.desktopTest.has_value() && !profile.desktopTest->paths.empty())
                {
                    spawn_ctx.desktop_test = profile.desktopTest;
                }
            }

            // A queued webtest row surviving a restart re-resolves
            // the profile's webTest block (a profile that lost it fails the row
            // at run time: reason "no-web-test-profile").
            if (row.action == "webtest")
            {
                const auto profile = kaarne::Build::resolve_build_profile(working_path);
                spawn_ctx.web_test = profile.webTest;
                spawn_ctx.web_test_env.assign(profile.env.begin(), profile.env.end());
                // The scope (and its already-clamped repeat) from the row.
                spawn_ctx.web_scope = web_test_scope_of_row(row);
            }
            // A queued scoped test row stays scoped
            // across a restart (its targets_json carries the scope; the gate
            // dir above is resolved for it too -- its slots live beside it).
            spawn_ctx.test_scope = test_scope_of_row(row);
            spawn_ctx.lane_base = TestScope::base_from_targets_json(row.action, row.targets_json);
            spawn_ctx.cases = TestScope::cases_from_targets_json(row.action, row.targets_json);
            spawn_ctx.cases_repeat = TestScope::cases_repeat_from_targets_json(row.action, row.targets_json);
            // Area scope: the same area at the same depth (the list itself is re-read at run time).
            spawn_ctx.area_id = TestScope::area_from_targets_json(row.action, row.targets_json);
            spawn_ctx.area_depth = TestScope::area_depth_from_targets_json(row.action, row.targets_json);
            spawn_ctx.storage = storage_selection;
            spawn_ctx.build_config = build_config;

            const int capacity = capacity_for_job(job_class, spawn_ctx.web_scope, spawn_ctx.test_scope);

            // The same
            // track_thread hand-off as the direct-start site above, not a
            // detach; see that site's own comment.
            Orchestrator::BuildJobScheduler::QueuedEntry entry{
                .job_id = row.job_id,
                .start =
                    [&write_queue, spawn_ctx]() mutable {
                        Orchestrator::BuildJobRegistry::instance().track_thread(
                            std::jthread(run_build_job_in_background, &write_queue, std::move(spawn_ctx)));
                    },
            };
            (void)Orchestrator::BuildJobScheduler::instance().try_start_or_enqueue(job_class, scheduler_key, std::move(entry), capacity);
        }
    }

    // ----------------------------------------------------------------------
    // The exported
    // live-output / queue-reason seams (ToolsBuild.hpp).
    // ----------------------------------------------------------------------

    bool build_job_takes_gate_lock(std::string_view action, std::string_view attempt_of)
    {
        return attempt_of.empty() && (action == "test" || action == "all");
    }

    // `configure` never needs ninja or the test binary; `webtest`
    // runs Node only, so it never waits on either machine-wide condition.
    bool build_job_needs_etiquette_check(std::string_view action)
    {
        return action == "build" || action == "test" || action == "all";
    }

    // ----------------------------------------------------------------------
    // The build tool's child
    // processes as Platform::CommandSpec argvs (ToolsBuild.hpp). Windows
    // lines are byte-identical to the hand-quoted strings they replaced
    // (tests/command_spec_test.cpp pins them against frozen copies).
    // ----------------------------------------------------------------------

    // The launcher runs under the platform's script host
    // (CommandHost::script): on Windows `cmd.exe /c "<launcher> <mode>
    // [targets]"` -- the well-known cmd.exe workaround for a quoted first
    // token followed by arguments: one extra pair of quotes around the WHOLE
    // inner command, not just the executable, otherwise cmd.exe's own
    // parsing of `/c "<path>" args` silently drops the surrounding quotes
    // and can misparse a path containing spaces. POSIX: `/bin/sh <launcher>
    // <mode> [targets]`. Arguments keep the old quote_arg
    // convention (WindowsQuoting::escape_quotes).
    //
    // `all`:
    // kaarne-build.bat's own
    // internal `:kaarne_do_all` dispatch (a `goto` landing on a
    // label positioned AFTER this launcher's own toolchain-init
    // CALL chain and sccache-identity-check block, both of
    // which spawn external processes first) can fail with
    // cmd.exe's own "The
    // system cannot find the batch label specified -
    // kaarne_do_all" -- while the SAME launcher's `configure`/
    // `build`/`test` modes (each reached via the SAME plain
    // `if /I ... goto` dispatch, just landing on one of the
    // three EARLIER labels) are reliable (the failure has no
    // exact deterministic trigger, even against a faithful
    // recreation of the real preamble run through the exact
    // same AgentProcess::spawn path this function itself uses).
    // Rather than depend
    // on a flaky, environment-sensitive cmd.exe behavior this
    // codebase cannot reliably reproduce or guard against
    // structurally, `all` is built here as THREE separate,
    // chained single-mode invocations of the SAME launcher
    // (`configure && build [targets] && test`) -- each going
    // through the SAME reliable per-mode dispatch `build`/
    // `configure`/`test` already use on their own, never
    // kaarne-build.bat's own internal `all` mode at all. `&&`
    // short-circuits exactly like `:kaarne_do_all`'s own
    // `if !errorlevel! neq 0 exit /b !errorlevel!` checks
    // between steps -- a failing configure never runs build or
    // test. `targets` (ninja targets) only ever apply to the
    // build step, matching kaarne_do_all's own KBLD_TARGETS
    // wiring (configure/test never read it).
    Platform::CommandSpec build_job_launcher_command(
        const std::filesystem::path& launcher_path, std::string_view action, const std::vector<std::string>& targets, BuildDesktopStep desktop)
    {
        const std::string launcher = kaarne::utf8_string(launcher_path);
        const auto invocation = [&launcher](std::string mode, const std::vector<std::string>& step_targets) {
            std::vector<Platform::CommandArg> words{launcher, std::move(mode)};
            for (const auto& target : step_targets)
            {
                words.emplace_back(target);
            }
            return words;
        };
        const bool all = action == "all";
        // The desktop target is the launcher's own `desktop` mode, no ninja targets.
        const auto first = all ? invocation("configure", {})
            : desktop == BuildDesktopStep::Target ? invocation("desktop", {})
                                                  : invocation(std::string(action), targets);
        Platform::CommandSpec spec;
        spec.host = Platform::CommandHost::script;
        spec.windows_quoting = Platform::WindowsQuoting::escape_quotes;
        spec.program = first.front();
        spec.args.assign(first.begin() + 1, first.end());
        if (all)
        {
            spec.and_then = {invocation("build", targets), invocation("test", {})};
            if (desktop == BuildDesktopStep::AfterAll)
            {
                spec.and_then.push_back(invocation("desktop", {"optional"}));
            }
        }
        return spec;
    }

    // A gate rerun runs the resolved profile.test line directly (see
    // BuildJobSpawnContext::direct_command's own comment): the configured
    // line verbatim, plus -- for a one-case rerun -- `-tc=<pattern>` as ONE
    // always-quoted token (run_single_red_rerun_chain's own comment says why).
    Platform::CommandSpec build_job_rerun_command(const std::string& resolved_test_command, std::optional<std::string_view> tc_pattern)
    {
        Platform::CommandSpec spec = Platform::CommandSpec::from_command_line(resolved_test_command);
        if (tc_pattern.has_value())
        {
            spec.args.emplace_back("-tc=" + std::string(*tc_pattern), Platform::WindowsQuoting::always_wrap);
        }
        return spec;
    }

    // ----------------------------------------------------------------------
    // The
    // exported test seams (ToolsBuild.hpp's own header comment). Same
    // mutex-guarded-static-override shape as BuildJobRegistry.cpp's own
    // gate_lock_test_image_name()/set_gate_lock_test_image_name_for_test.
    // ----------------------------------------------------------------------

    namespace
    {
        std::mutex& ninja_image_name_mutex()
        {
            static std::mutex mutex;
            return mutex;
        }

        std::string& ninja_image_name_override()
        {
            static std::string name;
            return name;
        }

        std::atomic<long long> etiquette_poll_interval_ms_for_test{0};
    } // namespace

    std::string ninja_process_image_name()
    {
        std::lock_guard<std::mutex> lock(ninja_image_name_mutex());
        const std::string& name = ninja_image_name_override();
        return name.empty() ? std::string("ninja.exe") : name;
    }

    void set_ninja_process_image_name_for_test(std::string name)
    {
        std::lock_guard<std::mutex> lock(ninja_image_name_mutex());
        ninja_image_name_override() = std::move(name);
    }

    // ----------------------------------------------------------------------
    // The browser bucket's etiquette wording, the footprint counting rule and
    // the seams (ToolsBuild.hpp).
    // ----------------------------------------------------------------------

    void set_etiquette_machine_processes_for_test(std::function<std::vector<Orchestrator::TrackedProcess>()> snapshot)
    {
        std::lock_guard<std::mutex> lock(etiquette_processes_override_mutex());
        etiquette_processes_override() = std::move(snapshot);
    }

    MachineLoadStatus machine_load_status()
    {
        ensure_foreign_load_sampler();
        refresh_foreign_load(/*force=*/false);
        auto& monitor = foreign_load_monitor();
        std::lock_guard<std::mutex> lock(monitor.mutex);
        MachineLoadStatus status;
        status.cpu_pct = monitor.cpu_pct;
        status.node_processes = monitor.node_processes;
        status.node_flood = monitor.node_processes > kForeignLoadNodeProcesses;
        const auto hysteresis = monitor.hysteresis_override.count() < 0 ? std::chrono::milliseconds(30'000) : monitor.hysteresis_override;
        status.cpu_sustained = monitor.tracker.sustained(SustainedLoadTracker::Clock::now(), hysteresis);
        return status;
    }

    void set_machine_load_for_test(std::function<MachineLoad()> reading)
    {
        auto& monitor = foreign_load_monitor();
        std::lock_guard<std::mutex> lock(monitor.mutex);
        monitor.test_reading = std::move(reading);
        // Start from a clean slate either way: the previous source's history means nothing to the next.
        monitor.tracker = SustainedLoadTracker{};
        monitor.previous_times.reset();
        monitor.cpu_pct.reset();
        monitor.node_processes = 0;
        monitor.last_refresh.reset();
    }

    void set_machine_cpu_times_for_test(std::function<std::optional<Platform::CpuTimes>()> read)
    {
        auto& monitor = foreign_load_monitor();
        std::lock_guard<std::mutex> lock(monitor.mutex);
        monitor.cpu_times_override = std::move(read);
        monitor.tracker = SustainedLoadTracker{};
        monitor.previous_times.reset();
        monitor.cpu_pct.reset();
        monitor.node_processes = 0;
        monitor.last_refresh.reset();
    }

    std::chrono::milliseconds foreign_load_hysteresis()
    {
        auto& monitor = foreign_load_monitor();
        std::lock_guard<std::mutex> lock(monitor.mutex);
        return monitor.hysteresis_override.count() < 0 ? std::chrono::milliseconds(30'000) : monitor.hysteresis_override;
    }

    void set_foreign_load_hysteresis_for_test(std::chrono::milliseconds hysteresis)
    {
        auto& monitor = foreign_load_monitor();
        std::lock_guard<std::mutex> lock(monitor.mutex);
        monitor.hysteresis_override = hysteresis;
    }

    std::string foreign_cpu_etiquette_reason(int cpu_pct)
    {
        return "BUILD ETIQUETTE: machine CPU " + std::to_string(cpu_pct) + " % (foreign load)";
    }

    std::string foreign_node_etiquette_reason(int node_processes)
    {
        return "BUILD ETIQUETTE: " + std::to_string(node_processes) + " node.exe running machine-wide (> " +
            std::to_string(kForeignLoadNodeProcesses) + "; foreign load)";
    }

    std::string browser_webtest_etiquette_reason(long long test_pid)
    {
        return "BUILD ETIQUETTE: browser webtest waits -- " + Orchestrator::gate_lock_test_image_name() + " already running (pid " +
            std::to_string(test_pid) + ")";
    }

    bool is_browser_footprint_image(std::string_view image)
    {
        std::string name = lowercase_ascii(kaarne::utf8_string(kaarne::path_from_utf8(std::string(image)).filename()));
        if (name.size() > 4 && name.ends_with(".exe"))
        {
            name.resize(name.size() - 4);
        }
        return name == "node" || name == "msedge" || name == "chrome" || name == "chromium";
    }

    void record_browser_footprint_sample(BrowserFootprint& footprint, const std::vector<Orchestrator::TrackedProcess>& members)
    {
        int browser = 0;
        for (const auto& member : members)
        {
            if (is_browser_footprint_image(member.image))
            {
                ++browser;
            }
        }
        footprint.peak_browser = std::max(footprint.peak_browser, browser);
        footprint.peak_tree = std::max(footprint.peak_tree, static_cast<int>(members.size()));
        ++footprint.samples;
    }

    std::chrono::milliseconds browser_footprint_sample_interval()
    {
        const long long configured = browser_footprint_interval_ms_for_test.load();
        return configured > 0 ? std::chrono::milliseconds(configured) : std::chrono::milliseconds(2000);
    }

    void set_browser_footprint_sample_interval_for_test(std::chrono::milliseconds interval)
    {
        browser_footprint_interval_ms_for_test.store(interval.count());
    }

    void set_browser_footprint_sampler_for_test(std::function<std::vector<Orchestrator::TrackedProcess>()> sampler)
    {
        std::lock_guard<std::mutex> lock(browser_footprint_sampler_mutex());
        browser_footprint_sampler_override() = std::move(sampler);
    }

    long long bytes_to_mb_ceil(std::uint64_t bytes)
    {
        constexpr std::uint64_t kMb = 1024ULL * 1024ULL;
        return static_cast<long long>((bytes + kMb - 1) / kMb);
    }

    nlohmann::json job_memory_summary_json(const Orchestrator::JobMemoryUsage& usage)
    {
        if (!usage.supported)
        {
            return nlohmann::json{{"supported", false}};
        }
        const auto limit_mb = [](std::uint64_t bytes) { return bytes == 0 ? nlohmann::json(nullptr) : nlohmann::json(bytes_to_mb_ceil(bytes)); };
        return nlohmann::json{
            {"supported", true},
            {"peakProcessCommitMb", bytes_to_mb_ceil(usage.peak_process_bytes)},
            {"peakJobCommitMb", bytes_to_mb_ceil(usage.peak_job_bytes)},
            {"limitProcessMb", limit_mb(usage.limit.process_bytes)},
            {"limitJobMb", limit_mb(usage.limit.job_bytes)},
        };
    }

    nlohmann::json memory_limit_hit_json(const Orchestrator::JobMemoryUsage& usage, const std::string& image)
    {
        const Orchestrator::MemoryLimitHit hit = usage.hits.empty() ? Orchestrator::MemoryLimitHit{} : usage.hits.front();
        const bool job = hit.kind == Orchestrator::MemoryLimitHit::Kind::job;
        return nlohmann::json{
            {"hit", job ? "job" : "process"},
            {"pid", hit.pid},
            {"image", image},
            {"limitMb", bytes_to_mb_ceil(job ? usage.limit.job_bytes : usage.limit.process_bytes)},
            {"peakProcessCommitMb", bytes_to_mb_ceil(usage.peak_process_bytes)},
            {"peakJobCommitMb", bytes_to_mb_ceil(usage.peak_job_bytes)},
        };
    }

    void set_build_job_temp_max_chars_for_test(std::size_t max_chars)
    {
        build_job_temp_max_chars_for_test.store(max_chars);
    }

    void set_post_attestation_hook_for_test(std::function<void(const std::string& job_id)> hook)
    {
        std::lock_guard<std::mutex> lock(stall_seams().mutex);
        stall_seams().post_attestation_hook = std::move(hook);
    }

    void set_cancel_settle_bound_for_test(std::chrono::milliseconds bound)
    {
        stall_seams().cancel_settle_ms.store(bound.count());
    }

    void set_stalled_job_lock_bound_for_test(std::chrono::milliseconds bound)
    {
        stall_seams().stalled_lock_ms.store(bound.count());
    }

    std::chrono::milliseconds build_etiquette_poll_interval()
    {
        const long long configured = etiquette_poll_interval_ms_for_test.load();
        return configured > 0 ? std::chrono::milliseconds(configured) : std::chrono::milliseconds(30000);
    }

    void set_build_etiquette_poll_interval_for_test(std::chrono::milliseconds interval)
    {
        etiquette_poll_interval_ms_for_test.store(interval.count());
    }

    BuildLogTail read_build_log_tail(
        const std::filesystem::path& log_path, std::size_t max_lines, std::size_t max_line_bytes, std::size_t max_total_bytes)
    {
        // Never more than this much of the file is read, however large the
        // log (a full doctest -d run is tens of MB) -- 40 lines of <= 1 KiB
        // always fit in it.
        constexpr std::uint64_t kTailWindowBytes = 64 * 1024;
        BuildLogTail out;
        std::error_code ec;
        const std::uint64_t size = std::filesystem::file_size(log_path, ec);
        if (ec)
        {
            return out;
        }
        out.size = size;
        const std::uint64_t start = size > kTailWindowBytes ? size - kTailWindowBytes : 0;
        std::ifstream file(log_path, std::ios::binary);
        if (!file.is_open())
        {
            return out;
        }
        file.seekg(static_cast<std::streamoff>(start), std::ios::beg);
        std::string buffer(static_cast<std::size_t>(size - start), '\0');
        file.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
        buffer.resize(static_cast<std::size_t>(std::max<std::streamsize>(file.gcount(), 0)));
        if (start > 0)
        {
            // The window almost certainly begins mid-line: drop that partial
            // first line (unless the whole window is one line).
            out.truncated = true;
            if (const auto newline = buffer.find('\n'); newline != std::string::npos)
            {
                buffer.erase(0, newline + 1);
            }
        }
        out.lines = split_and_cap_log_lines(buffer, max_lines, max_line_bytes, max_total_bytes, out.truncated);
        return out;
    }

    BuildLogRange read_build_log_range(const std::filesystem::path& log_path, std::uint64_t since, std::size_t max_bytes, bool final)
    {
        BuildLogRange out;
        out.since = since;
        out.next = since;
        std::error_code ec;
        const std::uint64_t size = std::filesystem::file_size(log_path, ec);
        if (ec)
        {
            // Not written yet (still queued) or pruned -- an honest empty
            // answer; the caller keeps its own offset.
            return out;
        }
        out.size = size;
        const std::uint64_t clamped = std::min(since, size);
        out.since = clamped;
        out.next = clamped;
        const std::uint64_t available = size - clamped;
        const std::size_t to_read = static_cast<std::size_t>(std::min<std::uint64_t>(available, max_bytes));
        if (to_read == 0)
        {
            return out;
        }
        std::ifstream file(log_path, std::ios::binary);
        if (!file.is_open())
        {
            return out;
        }
        file.seekg(static_cast<std::streamoff>(clamped), std::ios::beg);
        std::string buffer(to_read, '\0');
        file.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
        buffer.resize(static_cast<std::size_t>(std::max<std::streamsize>(file.gcount(), 0)));
        const bool more_after = clamped + buffer.size() < size;
        if (!final || more_after)
        {
            buffer.resize(buffer.size() - utf8_incomplete_suffix_length(buffer));
        }
        out.next = clamped + buffer.size();
        out.text = sanitize_utf8_lossy(buffer);
        return out;
    }

    // See the header.
    bool build_job_reports_case_progress(const Storage::BuildJobRow& row)
    {
        return row.status == "running" && row.action == "test" && !row.log_path.empty();
    }

    std::optional<double> build_history_per_case_sec(const std::vector<Storage::BuildJobRow>& history, std::string_view phase)
    {
        if (phase.empty())
        {
            return std::nullopt;
        }
        std::vector<double> samples;
        for (const auto& row : history)
        {
            if (row.action != "test" || row.status != "succeeded" || row.summary_json.find("\"phases\"") == std::string::npos)
            {
                continue;
            }
            const auto summary = nlohmann::json::parse(row.summary_json, nullptr, /*allow_exceptions=*/false);
            if (!summary.is_object() || !summary.contains("phases") || !summary["phases"].is_array())
            {
                continue;
            }
            for (const auto& record : summary["phases"])
            {
                if (!record.is_object() || record.value("name", "") != phase || record.value("status", "") != "succeeded" ||
                    !record.contains("durationSec") || !record["durationSec"].is_number() || !record.contains("summary") ||
                    !record["summary"].is_object() || !record["summary"].contains("total") || !record["summary"]["total"].is_number_integer())
                {
                    continue;
                }
                const int total = record["summary"]["total"].get<int>();
                const double duration = record["durationSec"].get<double>();
                if (total > 0 && duration > 0.0)
                {
                    samples.push_back(duration / total);
                }
            }
        }
        return Orchestrator::median_of(std::move(samples));
    }

    BuildCaseProgress build_job_case_progress(
        const Storage::BuildJobRow& row, const std::function<std::vector<Storage::BuildJobRow>()>& load_history)
    {
        BuildCaseProgress out;
        if (!build_job_reports_case_progress(row))
        {
            return out;
        }
        const auto progress = Orchestrator::BuildJobRegistry::instance().poll_case_progress(row.job_id, kaarne::path_from_utf8(row.log_path));
        out.phase = progress.phase;
        if (out.phase.empty())
        {
            if (const auto state = Orchestrator::BuildJobRegistry::instance().job_phase(row.job_id);
                state && (state->current == "concurrent" || state->current == "exclusive"))
            {
                out.phase = state->current;
            }
        }
        if (!progress.has_counter)
        {
            return out;
        }
        out.reported = true;
        out.cases_done = progress.done;
        out.cases_total = progress.total;
        if (load_history)
        {
            out.phase_eta_sec = Orchestrator::case_phase_eta_sec(build_history_per_case_sec(load_history(), out.phase), progress.total, progress.done);
        }
        return out;
    }

    std::optional<std::string> build_job_queue_reason(const Storage::BuildJobRow& row, int queue_position)
    {
        // A phased
        // test job run by THIS process: its own published wait reason, which
        // always names the phase it waits for (a running row, too: between
        // its concurrent and its exclusive phase it waits for the lock).
        if (auto state = (row.status == "queued" || row.status == "running") ? Orchestrator::BuildJobRegistry::instance().job_phase(row.job_id)
                                                                            : std::nullopt)
        {
            if (row.status == "queued" && queue_position > 0)
            {
                return std::string("waiting for a test slot on this repo (queue position ") + std::to_string(queue_position) + ")";
            }
            if (state->current == "concurrent-queued")
            {
                return "GATE-SLICES: waiting to start the CONCURRENT-SAFE phase (no gate lock needed) -- " +
                    (state->detail.empty() ? std::string("checking the machine-wide slots") : sanitize_utf8_lossy(state->detail));
            }
            if (state->current == "web-queued")
            {
                return "WEB SLOT: waiting for a machine-wide web-test slot (web-slot-N) -- " +
                    (state->detail.empty() ? std::string("checking the slots") : sanitize_utf8_lossy(state->detail));
            }
            if (state->current == "exclusive-queued")
            {
                const auto tickets = read_live_gate_tickets();
                const int index = find_job_gate_ticket(tickets, row.job_id);
                std::string where = index >= 0 ? "machine-wide gate queue position " + std::to_string(index + 1) + " of " + std::to_string(tickets.size())
                                               : std::string("registering its gate ticket");
                if (index > 0)
                {
                    where += " (head: " + sanitize_utf8_lossy(cap_log_line(tickets.front().owner, 512)) + ")";
                }
                else if (const auto owner = Orchestrator::read_gate_lock_owner(Orchestrator::resolve_gate_lock_dir().value))
                {
                    where += " (gate lock held by " + sanitize_utf8_lossy(cap_log_line(*owner, 512)) + ")";
                }
                return "GATE-SLICES: concurrent phase done; waiting for the machine-wide gate lock to run the EXCLUSIVE phase -- " + where;
            }
            if (state->current == "exclusive-draining")
            {
                // scope=cases / touched-exclusive drain BEFORE taking
                // the lock (head of the queue on its ticket); the full gate
                // drains holding it. Say which, from owner.txt.
                const auto owner = Orchestrator::read_gate_lock_owner(Orchestrator::resolve_gate_lock_dir().value);
                if (!owner || owner->find(Orchestrator::daemon_gate_lock_owner_marker(row.job_id)) == std::string::npos)
                {
                    return "GATE-SLICES: head of the machine-wide gate queue, owns no gate lock yet; waiting for other sessions' concurrent phases "
                           "to drain before the EXCLUSIVE phase -- " +
                        sanitize_utf8_lossy(state->detail);
                }
                return "GATE-SLICES: holds the gate lock; waiting for other sessions' concurrent phases to drain before the EXCLUSIVE phase -- " +
                    sanitize_utf8_lossy(state->detail);
            }
            return std::nullopt;
        }
        // A phased job ANOTHER process runs (no local
        // phase state): its own live ticket says what it waits for. A reader
        // ticket (phase=concurrent|quick) = its concurrent phase (also while
        // the row is already 'running' after a web/desktop phase); a running
        // row's phase=exclusive ticket = its exclusive phase.
        if ((row.status == "queued" || row.status == "running") && row.action == "test" && row.attempt_of.empty())
        {
            const auto tickets = read_live_gate_tickets();
            if (const int index = find_job_gate_ticket(tickets, row.job_id); index >= 0)
            {
                const auto& own = tickets[static_cast<std::size_t>(index)];
                const bool reader = is_reader_gate_ticket(own);
                if (reader || (row.status == "running" && own.phase == "exclusive"))
                {
                    std::string where = "machine-wide gate queue position " + std::to_string(index + 1) + " of " + std::to_string(tickets.size());
                    if (index > 0)
                    {
                        where += " (head: " + sanitize_utf8_lossy(cap_log_line(tickets.front().owner, 512)) + ")";
                    }
                    else if (const auto owner = Orchestrator::read_gate_lock_owner(Orchestrator::resolve_gate_lock_dir().value))
                    {
                        where += " (gate lock held by " + sanitize_utf8_lossy(cap_log_line(*owner, 512)) + ")";
                    }
                    if (reader)
                    {
                        return "GATE-SLICES: waiting to start the CONCURRENT-SAFE phase (no gate lock needed; a FIFO reader yields to the held lock "
                               "and to older tickets only) -- " +
                            where;
                    }
                    return "GATE-SLICES: concurrent phase done; waiting for the machine-wide gate lock to run the EXCLUSIVE phase -- " + where;
                }
            }
        }
        if (row.status != "queued")
        {
            return std::nullopt;
        }
        const auto row_class = job_class_for_action(row.action);
        if (queue_position > 0)
        {
            if (row_class == Orchestrator::BuildJobClass::Web && web_test_scope_of_row(row).browser)
            {
                return "waiting for the browser slot (one headless browser at a time, machine-wide; queue position " + std::to_string(queue_position) +
                    ")";
            }
            const char* label = row_class == Orchestrator::BuildJobClass::Test ? "test" : row_class == Orchestrator::BuildJobClass::Web ? "web" : "build";
            // The web class is one machine-wide bucket (kWebSchedulerKey), not per repo/worktree.
            return std::string("waiting for a ") + label +
                (row_class == Orchestrator::BuildJobClass::Web ? " slot (machine-wide web-test cap, web-slot-N; queue position "
                                                               : " slot on this repo (queue position ") +
                std::to_string(queue_position) + ")";
        }
        // queue_position == 0 means this row already holds its scheduler
        // slot (BuildJobScheduler already invoked its own `start` closure);
        // if it is STILL 'queued', run_build_job_in_background's own job
        // thread is blocked on wait_for_build_etiquette (checked first) or,
        // further below, wait_for_gate_lock -- this mirrors that exact
        // order so the reported reason always matches what is actually
        // holding the job back right now.
        if (build_job_needs_etiquette_check(row.action))
        {
            const EtiquetteCheck check = check_build_etiquette(row.action);
            // Any scope waits on foreign load.
            if (check.block == EtiquetteBlock::ForeignCpu)
            {
                return foreign_cpu_etiquette_reason(check.cpu_pct);
            }
            if (check.block == EtiquetteBlock::ForeignNode)
            {
                return foreign_node_etiquette_reason(check.node_processes);
            }
            if (test_scope_of_row(row) == TestScope::Kind::Full && check.block == EtiquetteBlock::NinjaBusy)
            {
                return "BUILD ETIQUETTE: " + std::to_string(check.ninja_count) + " " + ninja_process_image_name() +
                    " running machine-wide (>= 2)";
            }
            if (test_scope_of_row(row) == TestScope::Kind::Full && check.block == EtiquetteBlock::TestRunning)
            {
                return "BUILD ETIQUETTE: " + Orchestrator::gate_lock_test_image_name() + " already running (pid " +
                    std::to_string(check.test_pid.value_or(0)) + ")";
            }
        }
        // A browser-scope webtest
        // holding its bucket slot and still 'queued' is in run_web_test_job's
        // etiquette wait (or, for an instant once it cleared, the node probe).
        if (row_class == Orchestrator::BuildJobClass::Web && web_test_scope_of_row(row).browser)
        {
            const EtiquetteCheck check = check_build_etiquette(kBrowserWebtestEtiquetteAction);
            if (check.block == EtiquetteBlock::BrowserWaitsForTests)
            {
                return browser_webtest_etiquette_reason(check.test_pid.value_or(0));
            }
            return std::nullopt;
        }
        if (!row_takes_gate_lock(row))
        {
            return std::nullopt;
        }
        // behind an older live ticket: name the
        // machine-wide position and the head, not the lock holder (the head
        // takes the lock next, not this job).
        {
            const auto tickets = read_live_gate_tickets();
            if (const int index = find_job_gate_ticket(tickets, row.job_id); index > 0)
            {
                return "machine-wide gate queue position " + std::to_string(index + 1) + " of " + std::to_string(tickets.size()) + " (" +
                    std::to_string(index) + " older ticket(s) ahead; head: " + sanitize_utf8_lossy(cap_log_line(tickets.front().owner, 512)) + ")";
            }
        }
        const std::filesystem::path dir = Orchestrator::resolve_gate_lock_dir().value;
        std::error_code ec;
        if (!std::filesystem::exists(dir, ec) || ec)
        {
            return std::nullopt;
        }
        const auto owner = Orchestrator::read_gate_lock_owner(dir);
        if (!owner)
        {
            return "gate lock " + sanitize_utf8_lossy(kaarne::utf8_string(dir)) + " held (no owner.txt -- reclaimed once older than " +
                std::to_string(Orchestrator::kUnparseableGateLockOwnerGrace.count()) + " s with no " + Orchestrator::gate_lock_test_image_name() + " running)";
        }
        if (owner->find(Orchestrator::daemon_gate_lock_owner_marker(row.job_id)) != std::string::npos)
        {
            return std::nullopt; // its own lock -- it is starting right now
        }
        // "<unparseable, N bytes>" for an empty/NUL/pid-less owner.
        const std::string owner_text = sanitize_utf8_lossy(cap_log_line(Orchestrator::gate_lock_owner_display(*owner), 512));
        if (owner->starts_with("daemon job "))
        {
            return "gate lock held by " + owner_text;
        }
        return "manual gate lock held by " + owner_text + Orchestrator::gate_lock_owner_stale_note(*owner);
    }
} // namespace kaarne::Mcp::Tools
