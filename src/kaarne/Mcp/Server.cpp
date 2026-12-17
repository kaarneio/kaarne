// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Brand.hpp"
#include "kaarne/Mcp/Server.hpp"
#include "kaarne/HomeMigration.hpp"
#include "kaarne/Mcp/CodexMemoryContext.hpp" // MemoryContextService (memory_context_service_)
#include "kaarne/Mcp/FlowEngine.hpp" // The daemon tick runs the (dark-by-default) flow engine
#include "kaarne/Mcp/LeadStallWarning.hpp" // The watchdog tick raises the lead-without-successor warning
#include "kaarne/Mcp/LaunchPreflight.hpp" // close_proven_dead_running_sessions, run by the daemon tick
#include "kaarne/Storage/HangHealth.hpp"

#include "kaarne/BuildProfile/BuildProfileDetector.hpp"
#include "kaarne/BuildProfile/ContentProfile.hpp"
#include "kaarne/Embedding/HttpProvider.hpp"
#include "kaarne/Embedding/OllamaProvider.hpp"
#include "kaarne/Env.hpp"
#include "kaarne/Hash.hpp"
#include "kaarne/Indexing/DirectoryIndexJob.hpp"
#include "kaarne/Indexing/DirectoryWalk.hpp"
#include "kaarne/Indexing/IndexConfig.hpp"
#include "kaarne/Json.hpp"
#include "kaarne/Mcp/DaemonJobTrace.hpp" // job/parent/breakaway on the startup line
#include "kaarne/Mcp/BuildInfo.hpp" // to_iso_utc_seconds for the embedding holder
#include "kaarne/KaarneInitMcpJson.hpp"
#include "kaarne/LogPath.hpp"
#include "kaarne/Mcp/CommitWatchdog.hpp" // ticked by the hang watchdog
#include "kaarne/Platform/SystemInfo.hpp"
#include "kaarne/Storage/SessionProcessStore.hpp"
#include "kaarne/Platform/ProcessTable.hpp" // start_token / process_listed for the adopt pass
#include "kaarne/Platform/Time.hpp"         // utc_iso8601_now for the sweep's snapshot_at
#include "kaarne/SecretFiles.hpp"
#include "kaarne/Mcp/ExternalSessionId.hpp" // persisted-row resume-handle scan
#include "kaarne/Mcp/RoleBinding.hpp"
#include "kaarne/Mcp/RoleProviderResolver.hpp"
#include "kaarne/Mcp/Tools/Registry.hpp"
#include "kaarne/Mcp/Tools/ToolHelpers.hpp"
#include "kaarne/Mcp/Tools/ToolsBuild.hpp" // reconcile_queued_build_jobs_at_startup, called once `server` exists below
#ifndef KAARNE_ENABLE_DEBUG_TOOLS
#error "KAARNE_ENABLE_DEBUG_TOOLS must be defined to 0 or 1 (CMakeLists.txt sets it PUBLIC on kaarne_mcp) -- an undefined value would silently read as OFF"
#endif
#if KAARNE_ENABLE_DEBUG_TOOLS
#include "kaarne/Mcp/Tools/ToolsDebug.hpp" // The `debug` tool's in-memory per-session override store
#endif
#include "kaarne/Mcp/Tools/ToolsOrchestrator.hpp"
#include "kaarne/Orchestrator/BuildJobRegistry.hpp" // ~Server() cancels/joins build job threads before write_queue_ dies
#include "kaarne/Orchestrator/AgentHostClient.hpp" // The session-age tick sweeps stale host images
#include "kaarne/Orchestrator/SessionReapInputs.hpp" // The session-age reap tick
#include "kaarne/Orchestrator/RootsConfig.hpp"
#include "kaarne/Orchestrator/FolderCensus.hpp" // The refresher's folder census
#include "kaarne/Orchestrator/ReclaimTick.hpp"  // The reclaim listing
#include "kaarne/Orchestrator/FreeSpaceFloor.hpp" // the budget and the free-space floor
#include "kaarne/Storage/OrgChartStore.hpp" // tell_user_once, the floor breach notice
#include "kaarne/Parsing/Languages.hpp"
#include "kaarne/Parsing/TreeSitterParser.hpp"
#include "kaarne/ProjectRoot.hpp"
#include "kaarne/Providers/AiConfig.hpp"
#include "kaarne/Storage/AgentNotificationStore.hpp"
#include "kaarne/Storage/AgentProfileStore.hpp"
#include "kaarne/Storage/AgentSessionStore.hpp"
#include "kaarne/Storage/BlobStore.hpp"
#include "kaarne/Storage/RemoteVectorStore.hpp"
#include "kaarne/Storage/BuildJobStore.hpp" // reconcile_build_jobs_at_startup, called alongside reconcile_runner_sessions below
#include "kaarne/Storage/JobStore.hpp" // The job table, JobRunner
#include "kaarne/Storage/DeliveryAttemptStore.hpp" // reap_delivery_attempts, the writer's idle-maintenance pass
#include "kaarne/Storage/Embeddings.hpp"
#include "kaarne/Storage/MemoryStore.hpp"
#include "kaarne/Storage/PeriodicBackup.hpp"
#include "kaarne/Storage/PrincipalStore.hpp"
#include "kaarne/Storage/Dump.hpp"
#include "kaarne/Storage/Retry.hpp"
#include "kaarne/Storage/RepoStore.hpp"
#include "kaarne/Storage/RunnerStore.hpp"
#include "kaarne/Storage/Schema.hpp"
#include "kaarne/Storage/Search.hpp"
#include "kaarne/Storage/SymbolStore.hpp"
#include "kaarne/Storage/TranscriptStore.hpp"
#include "kaarne/Mcp/Tools/RepoTarget.hpp" // The renamed-workspace note
#include "kaarne/Storage/WorkspaceStore.hpp"
#include "kaarne/Utf8Path.hpp"

#ifdef KAARNE_ENABLE_THREADING
#include <Threadix/Core/Threadpool.h>
#endif

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <map>
#include <mutex>
#include <random>
#include <sstream>
#include <string>
#include <system_error>
#include <unordered_set>
#include <utility>
#include <vector>

namespace kaarne::Mcp
{
    // Freeze-trap selftest: holds the daemon's REAL
    // dispatch_mutex_ (published through dispatch_holder_, exactly as a
    // tool call would) for FreezeTrap::kSelftestHoldMs, past the trap's 20 s
    // threshold. The trap's dump must name THIS function in the holder
    // thread's stack. Runs only under KAARNE_FREEZE_TRAP_SELFTEST=1; a stop
    // request ends the hold early.
    void freeze_trap_selftest_hold(std::stop_token stop, std::mutex* mutex, Storage::ActivityMarker* holder)
    {
        const Server::ScopedMutexHoldTimer hold(*mutex, "freeze-trap selftest: freeze_trap_selftest_hold", holder);
        const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(FreezeTrap::kSelftestHoldMs);
        while (!stop.stop_requested() && std::chrono::steady_clock::now() < until)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
    }

    // Out-of-line definition of the
    // static thread_local declared in Server::ScopedMutexHoldTimer
    // (Server.hpp) — see that declaration's own comment and the
    // constructor/destructor for the full reasoning (each timer owns its
    // own excluded_ms_ accumulator; this pointer routes note_unlocked_ms
    // calls to whichever timer is currently active on the calling thread).
    thread_local std::atomic<long long>* Server::ScopedMutexHoldTimer::t_current_excluded_ms = nullptr;

    namespace
    {
        // The daily pass's cadence is a setting, not a constant here:
        // Orchestrator::reap_run_interval() (default 24 h,
        // 0.25..168 h), read live by ReapScheduler before every wait.

        // The
        // session-AGE reaper's own cadence, on the SAME thread as the daily
        // sweep above but NOT sleep-24h-first: the daemon may restart
        // every few hours, so a 24h-first tick would never fire. First tick
        // shortly after startup, then hourly; its own settings
        // (RootsConfig session_reap_enabled/session_reap_after_hours) are
        // re-read every tick and it is a no-op unless enabled.
        constexpr std::chrono::minutes kSessionReapFirstDelay{10};
        constexpr std::chrono::hours kSessionReapTickInterval{1};

        // main.cpp's http_port_from_env() treats
        // KAARNE_HTTP_PORT as unset (falls back to stdio, logs a warning)
        // when its value isn't a real 1-65535 port number — the periodic-
        // backup gate below used to just check .has_value(), which would
        // disagree with main.cpp on a malformed value (main.cpp: "this is
        // a stdio process," the gate: "this is the dashboard, start
        // backing up"). Mirrors main.cpp's own validation exactly rather
        // than sharing code with it (that free function is private to
        // main.cpp's own anonymous namespace, and duplicating four lines
        // of std::from_chars is cheaper than exporting a shared helper for
        // one caller).
        [[nodiscard]] bool has_valid_http_port_env()
        {
            auto value = brand_env("HTTP_PORT");
            if (!value)
            {
                return false;
            }
            int port = 0;
            const auto result = std::from_chars(value->data(), value->data() + value->size(), port);
            return result.ec == std::errc{} && port > 0 && port <= 65535;
        }

        // Server::daemon_
        // proxy_token_'s own value, minted once per dashboard-process
        // lifetime. Same std::random_device + hex-encode shape Orchestrator::
        // AgentSessionRegistry.cpp's own generate_agent_session_id() uses,
        // widened to 32 bytes (64 hex chars) to match Storage::PrincipalStore
        // ::generate_token()'s own entropy budget — this IS a bearer
        // credential (unlike an agent_session id, which that file's own
        // comment is explicit is NOT one), so it needs guess-resistance, not
        // just collision-resistance. Deliberately not shared code with
        // either of those two: PrincipalStore's own generator is private to
        // its own translation unit, and Mcp/ has no dependency on Storage/
        // this early in create() worth introducing for one function.
        [[nodiscard]] std::string generate_daemon_proxy_token()
        {
            std::random_device rd;
            std::array<unsigned char, 32> bytes{};
            for (auto& byte : bytes)
            {
                byte = static_cast<unsigned char>(rd() & 0xFFu);
            }
            std::ostringstream oss;
            for (const auto byte : bytes)
            {
                oss << std::hex << std::setw(2) << std::setfill('0') << static_cast<int>(byte);
            }
            return oss.str();
        }

        // The sidecar fallback
        // half of the daemon-coordinate propagation fix: read back
        // whatever write_daemon_sidecar (KaarneInitMcpJson.cpp) wrote to
        // `<project_root>/.kaarne/daemon.json` at provisioning time. Only
        // ever CONSULTED when the environment variables themselves came up
        // empty (see the call site below) — this is a second channel for
        // the exact same two values, never a source of truth on its own.
        // `project_root` mirrors resolve_database_path's own precedence
        // (KAARNE_PROJECT_ROOT is what write_mcp_json_stdio/
        // write_daemon_sidecar actually key the worktree path on) with a
        // relative "./.kaarne/daemon.json" fallback matching write_
        // lifecycle_log's own "next to whatever cwd happens to be" degrade
        // for the rare case a caller has neither. Every failure mode here
        // (missing file, unreadable, malformed JSON, wrong field types) is
        // silent and returns an empty result — a best-effort recovery path
        // must never make startup noisier or less reliable than simply
        // having no daemon coordinates at all.
        struct DaemonSidecar
        {
            std::optional<std::string> url;
            std::optional<std::string> token;
            // Which of the two candidate paths
            // actually supplied `url`/`token` above, non-secret (never the
            // token itself), purely so the "daemon-coords source=sidecar"
            // log line below can say which one it was without ever
            // printing the token alongside it.
            std::string path;
            // Which read-order
            // slot answered: "cwd" | "project-root" | "home" (empty for an
            // explicit KAARNE_DAEMON_SIDECAR=<path> override). Logged as
            // `via=` on the daemon-coords line.
            std::string via;
        };

        [[nodiscard]] DaemonSidecar read_daemon_sidecar_at(const std::filesystem::path& sidecar_path)
        {
            std::error_code exists_ec;
            if (!std::filesystem::exists(sidecar_path, exists_ec) || exists_ec)
            {
                return {};
            }
            // This file carries the daemon token -- warn loudly (never refuse) if it is group/world
            // accessible. Once per process per path; POSIX only (Windows reports nothing).
            warn_if_secret_file_loose(sidecar_path, "daemon.json");

            std::ifstream in(sidecar_path, std::ios::binary);
            if (!in)
            {
                return {};
            }
            std::ostringstream buffer;
            buffer << in.rdbuf();
            const auto parsed = nlohmann::json::parse(buffer.str(), nullptr, false);
            if (parsed.is_discarded() || !parsed.is_object())
            {
                return {};
            }

            DaemonSidecar result;
            if (const auto it = parsed.find("daemon_url"); it != parsed.end() && it->is_string() && !it->get<std::string>().empty())
            {
                result.url = it->get<std::string>();
            }
            if (const auto it = parsed.find("daemon_token"); it != parsed.end() && it->is_string() && !it->get<std::string>().empty())
            {
                result.token = it->get<std::string>();
            }
            if (result.url || result.token)
            {
                result.path = sidecar_path.string();
            }
            return result;
        }

        // The read-side half of the bootstrap:
        // the sidecar is written into the RESPAWNED session's
        // own working dir, which for a worktree session is the worktree
        // itself, NOT KAARNE_PROJECT_ROOT (that env var is generated at
        // provisioning time pointing at the repo root the worktree was
        // created FROM — KaarneInitMcpJson.cpp's own write_mcp_json_stdio,
        // via Worktree.cpp's entry.generate(dest, worktree_path,
        // repo_root) — a DIFFERENT path than where the daemon writes the
        // sidecar, Worktree.cpp's own write_daemon_sidecar(worktree_path,
        // ...) call). A nested kaarne.exe's own cwd IS that working dir
        // (whatever spawned it set cwd to it), so `./.kaarne/daemon.json`
        // relative to cwd is tried FIRST; `<project_root>/.kaarne/
        // daemon.json` is the fallback for every other launch shape where
        // project_root and cwd already agree (a plain, non-worktree
        // session) or where cwd's own attempt came up empty. Does NOT
        // change what KAARNE_PROJECT_ROOT itself means or is used for
        // elsewhere (database-path resolution) — this is purely which
        // FILE gets opened to recover these two values.
        [[nodiscard]] DaemonSidecar read_daemon_sidecar(const std::optional<std::string>& project_root)
        {
            if (auto cwd_result = read_daemon_sidecar_at(brand_file_for_read(std::filesystem::path("."), "daemon.json"));
                cwd_result.url || cwd_result.token)
            {
                cwd_result.via = "cwd";
                return cwd_result;
            }
            if (project_root && !project_root->empty())
            {
                if (auto root_result = read_daemon_sidecar_at(brand_file_for_read(std::filesystem::path(*project_root), "daemon.json"));
                    root_result.url || root_result.token)
                {
                    root_result.via = "project-root";
                    return root_result;
                }
            }
            // Last resort: the
            // user-profile sidecar the daemon rewrites at every boot
            // (HttpServer.cpp's backfill Phase 0). Also what a cwd-is-the-
            // profile process would already have found in the cwd slot
            // above; listed explicitly so a nested process launched with
            // some OTHER cwd and no usable project root still recovers.
            if (auto home_result = read_daemon_sidecar_at(Orchestrator::kaarne_home_dir() / "daemon.json");
                home_result.url || home_result.token)
            {
                home_result.via = "home";
                return home_result;
            }
            return {};
        }

        // An explicit
        // override for the sidecar-discovery CHANNEL itself, distinct from
        // the two candidate files read_daemon_sidecar already tries above.
        // Exists because an ambient ".kaarne/daemon.json" sitting in
        // whatever directory a nested process (or a test binary simulating
        // one) happens to run from can silently answer this lookup with a
        // REAL daemon's coordinates — e.g. a live
        // sidecar in the repo root picked up by a test that
        // assumed a coordless nested server. "off" (case-insensitive) lets
        // a caller that knows its cwd/project_root may be contaminated
        // disable sidecar discovery entirely; any other non-empty value
        // pins discovery to exactly that one file, skipping both of
        // read_daemon_sidecar's own candidates (no cwd/project_root
        // fallback). KAARNE_DAEMON_URL/TOKEN are read before this is ever
        // consulted (see the call site below) and are never affected by
        // this knob either way.
        enum class SidecarMode
        {
            Default,
            Disabled,
            Override,
        };

        struct SidecarConfig
        {
            SidecarMode mode = SidecarMode::Default;
            std::string override_path;
        };

        [[nodiscard]] SidecarConfig parse_daemon_sidecar_mode(const std::optional<std::string>& raw)
        {
            if (!raw || raw->empty())
            {
                return {};
            }
            std::string lowered = *raw;
            std::transform(lowered.begin(), lowered.end(), lowered.begin(),
                           [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
            if (lowered == "off")
            {
                return SidecarConfig{SidecarMode::Disabled, {}};
            }
            return SidecarConfig{SidecarMode::Override, *raw};
        }

        // v1 simplification, not a locked design: task_status's
        // wire-format status string. A free function rather
        // than a nested ternary chain now that there are six states — the
        // mapping itself is the whole point, not an expression to be clever
        // about.
        [[nodiscard]] const char* task_status_to_string(Tasks::TaskStatus status)
        {
            switch (status)
            {
            case Tasks::TaskStatus::Working:
                return "working";
            case Tasks::TaskStatus::Completed:
                return "completed";
            case Tasks::TaskStatus::CompletedWithWarnings:
                return "completed_with_warnings";
            case Tasks::TaskStatus::CompletedWithErrors:
                return "completed_with_errors";
            case Tasks::TaskStatus::Failed:
                return "failed";
            case Tasks::TaskStatus::Cancelled:
                return "cancelled";
            }
            return "failed"; // unreachable — every enumerator handled above
        }

        // Renders one Indexing::Warning back into the exact English text
        // index_directory has always returned — the structured
        // {code, path} shape exists so a future,
        // non-English-parsing consumer (a dashboard, for
        // one) has something better to render than this function's output,
        // not because today's response shape needed to change. `extension`
        // is only needed for the one message that mentions it.
        [[nodiscard]] std::string render_index_directory_warning(const Indexing::Warning& warning, std::string_view extension)
        {
            if (warning.code == "no_git_root")
            {
                return "no .git found under or above \"" + warning.path + "\" — Kaarne cannot consult this repository's real .gitignore "
                       "rules and falls back to a built-in exclusion list (dotfiles/dotfolders, build/_deps/node_modules/cmake-build-*). "
                       "If secrets live outside that list, they may be indexed.";
            }
            if (warning.code == "git_unavailable")
            {
                return "found .git under or above \"" + warning.path + "\" but could not run git (not installed, or `git ls-files` "
                       "failed) — falling back to a built-in exclusion list (dotfiles/dotfolders, build/_deps/node_modules/"
                       "cmake-build-*). If secrets live outside that list, they may be indexed.";
            }
            if (warning.code == "broken_git_boundary")
            {
                return "nested git boundary \"" + warning.path + "\" (a submodule or nested worktree) could not be queried — likely "
                       "uninitialized or broken. Its files are not included in this index at all (not even via the fallback heuristic); "
                       "run `git submodule update --init` (or equivalent) and re-index if they should be.";
            }
            if (warning.code == "include_not_regular_file")
            {
                return "`include` entry \"" + warning.path + "\" is not a regular file — skipped";
            }
            if (warning.code == "include_extension_mismatch")
            {
                return "`include` entry \"" + warning.path + "\" does not match extension \"" + std::string(extension) + "\" — skipped";
            }
            return warning.code + ": " + warning.path; // defensive fallback — unreachable given the fixed code set above
        }

        // Storage::EndpointRow carries a real
        // `dimensions` column, so resolve_embedding_role_provider resolves
        // a fully DB-backed EmbeddingConfig (endpoint AND vector width)
        // when both are configured. A DB endpoint resolved for the
        // "embeddings" role but with no `dimensions` value recorded yet
        // (or not Raw-capable, which that resolver
        // now enforces) falls through to the fully env-driven path below
        // rather than half-configuring an endpoint — still a disclosed
        // gap for that one case, not a silent one.
        //
        // Also reports WHICH source answered ("db_role" | "env"),
        // so /api/status can say where the live provider came from.
        [[nodiscard]] std::optional<Providers::EmbeddingConfig> resolve_embedding_config(
            Storage::Database& db, const Providers::LocalSecretStore& secrets, std::string& source)
        {
            if (auto config = resolve_embedding_role_provider(db, secrets))
            {
                source = "db_role";
                return config;
            }
            if (auto config = Providers::resolve_embedding_config_from_env())
            {
                source = "env";
                return config;
            }
            source = "none";
            return std::nullopt;
        }

        // A deliberately left gap: no config file
        // or CLI flag exists yet to turn embeddings on, and they must
        // stay fully optional either way — so this resolves
        // through resolve_embedding_config just above (DB role default
        // first, Providers::resolve_embedding_config_from_env as the
        // fallback), and any
        // missing/invalid setting (or a provider construction failure, e.g.
        // a rejected non-loopback URL) just means the server starts with no
        // provider, never a startup failure. The core must not depend on a
        // model server being reachable. The resolved backend selects which
        // wire shape to speak — Http keeps every pre-existing deployment on
        // HttpProvider exactly as before; Ollama actually
        // reaches Embedding::OllamaProvider, not dead code.
        //
        // Builds a whole EmbeddingProviderHolder::Snapshot (the
        // provider plus where it came from and what it is), not a bare
        // provider, and runs at startup AND on every reload. A rejected
        // config keeps its source/model/baseUrl and records config_error,
        // so /api/status can say "configured in the DB but rejected: why"
        // instead of a bare configured=false. No network call here.
        [[nodiscard]] EmbeddingProviderHolder::Snapshot build_embedding_snapshot(
            Storage::Database& db, const Providers::LocalSecretStore& secrets)
        {
            EmbeddingProviderHolder::Snapshot snapshot;
            auto config = resolve_embedding_config(db, secrets, snapshot.source);
            if (!config)
            {
                return snapshot;
            }
            snapshot.model = config->endpoint.model;
            snapshot.dimensions = config->dimensions;
            snapshot.base_url = config->endpoint.base_url;
            snapshot.allow_remote = config->endpoint.allow_remote;

            const auto rejected = [&snapshot](const Error& error) {
                std::cerr << "Kaarne: embedding provider config rejected (" << error.message << "); running with no embedding provider"
                          << std::endl;
                snapshot.config_error = "embedding provider config rejected: " + error.message;
            };
            switch (config->endpoint.backend)
            {
                case Providers::Backend::Http:
                {
                    snapshot.backend = "http";
                    auto provider = Embedding::HttpProvider::create(Embedding::HttpProvider::Config{
                        .base_url = config->endpoint.base_url,
                        .model = config->endpoint.model,
                        .dimensions = config->dimensions,
                        .token = config->endpoint.token,
                        .allow_remote = config->endpoint.allow_remote,
                    });
                    if (!provider)
                    {
                        rejected(provider.error());
                        return snapshot;
                    }
                    snapshot.provider = std::make_shared<const Embedding::HttpProvider>(std::move(*provider));
                    return snapshot;
                }
                case Providers::Backend::Ollama:
                {
                    snapshot.backend = "ollama";
                    auto provider = Embedding::OllamaProvider::create(Embedding::OllamaProvider::Config{
                        .base_url = config->endpoint.base_url,
                        .model = config->endpoint.model,
                        .dimensions = config->dimensions,
                        .token = config->endpoint.token,
                        .allow_remote = config->endpoint.allow_remote,
                    });
                    if (!provider)
                    {
                        rejected(provider.error());
                        return snapshot;
                    }
                    snapshot.provider = std::make_shared<const Embedding::OllamaProvider>(std::move(*provider));
                    return snapshot;
                }
            }
            return snapshot; // unreachable — every Backend enumerator is handled above
        }

        // interval between background transcript-drain
        // passes (run_transcript_drain below). This is the "your call —
        // justify whichever" the SSE route's own comment left open (it
        // chose poll-on-request instead, "left for a future
        // background-loop pass once there's a real multi-viewer/
        // durability need to justify one" — this is that pass). 2
        // seconds: frequent enough that an unwatched session's transcript
        // never sits stale for long (this is a durability net, not a live
        // relay — an actual SSE viewer still gets its own ~200ms-tick
        // freshness, untouched by this), cheap enough to sweep every live
        // session continuously without meaningfully competing with
        // dispatch_mutex_'s other holders. Not exposed as an env var/CLI
        // flag yet — same "state the choice, don't bury it, revisit if it
        // ever needs tuning" reasoning as Storage::kBackupInterval.
        constexpr std::chrono::milliseconds kTranscriptDrainInterval{2000};

        // This loop used to sweep every id
        // in registry->list_session_ids() UNBOUNDED, in one pass, under
        // dispatch_mutex_ (the SAME mutex every tool call and HTTP route
        // takes, Server::dispatch). Because AgentSessionRegistry::stop()
        // never erase()s (a deliberate two-step — see its own header
        // comment), that list only ever grew for the life of the process,
        // so the lock hold time was unbounded by construction: confirmed
        // live at 5.5+ seconds, freezing every concurrent tool call (e.g.
        // pressing Enter to send a chat message) for that long. Capping at
        // a fixed session COUNT per tick (not a wall-clock budget) bounds
        // worst-case hold time to this many cheap iterations
        // (Tools::drain_and_persist_session_output's own header comment: a
        // mutex+buffer-move, not a blocking read) regardless of how large
        // the backlog has grown — paired with Tools::drain_and_reap_sessions
        // actually erasing exited sessions as it goes (its own header
        // comment), the backlog this loop sweeps stays close to the live
        // session count instead of growing forever. 200 is comfortably
        // above any realistic concurrent-live-session count (the
        // cap is 8 running children per launching session) — a
        // round, generous number, not tuned to a measured per-iteration
        // cost; revisit if that assumption ever stops holding.
        constexpr std::size_t kTranscriptDrainBudgetPerTick = 200;

        // The git-config-watch detector's own cadence, piggybacked on
        // run_transcript_drain (reuse an
        // EXISTING tick rather than inventing a new timer/thread) instead
        // of running every single kTranscriptDrainInterval (2s) tick: each
        // pass spawns one `git config --list --show-origin` subprocess per
        // repo this machine has a local checkout for
        // (Server::run_git_config_watch_pass below), and the
        // bar is "detection <= 60s," not "every 2s" — 15 ticks
        // * 2s = 30s worst case, comfortably under that bar with margin to
        // spare. Fires on tick 0 too (see run_transcript_drain's own
        // modulo check) so a freshly started daemon doesn't wait out one
        // full stride before its first pass.
        constexpr std::size_t kGitConfigWatchTickStride = 15;

        // At most this many `git config
        // --list` reads per config-watch pass; the rest of the distinct
        // repos wait for the next pass (a rotating cursor, so every repo is
        // still read within ceil(repos / budget) passes). After the
        // common-dir de-dup and the unchanged-stamp skip
        // (Orchestrator::check_git_config_drift) a pass normally spawns
        // nothing at all; the budget only bounds the worst case (every
        // config file just changed, many distinct repos).
        constexpr std::size_t kGitConfigWatchSpawnBudgetPerPass = 8;

        // What GET /api/status reports
        // under `backgroundGit` (Server::background_git_status_json): the
        // last run of each background git pass of THIS process. Leaf mutex,
        // held only to copy/update the record.
        struct BackgroundGitPassRecord
        {
            std::string last_run_at; // "" = never ran in this process
            std::int64_t last_duration_ms = 0;
            std::uint64_t last_spawns = 0;
            std::size_t last_repos = 0;     // registrations seen
            std::size_t last_roots = 0;     // distinct repositories (common git dirs) among them
            std::size_t last_unchanged = 0; // config-watch: skipped, config files unchanged
            std::size_t last_deferred = 0;  // config-watch: left for the next pass by the spawn budget
            std::string last_result;        // "ok" | an error / reap status
            std::uint64_t runs = 0;
            std::uint64_t total_spawns = 0;
        };

        std::mutex& background_git_status_mutex()
        {
            static std::mutex mutex;
            return mutex;
        }
        BackgroundGitPassRecord& config_watch_record()
        {
            static BackgroundGitPassRecord record;
            return record;
        }
        BackgroundGitPassRecord& worktree_reap_record()
        {
            static BackgroundGitPassRecord record;
            return record;
        }
        std::mutex& config_watch_cursor_mutex()
        {
            static std::mutex mutex;
            return mutex;
        }
        std::size_t& config_watch_cursor()
        {
            static std::size_t cursor = 0;
            return cursor;
        }
        std::atomic<std::int64_t>& worktree_reap_interval_seconds_seen()
        {
            static std::atomic<std::int64_t> seconds{-1}; // -1 = the reap thread never armed in this process
            return seconds;
        }

        // The
        // context-rotation driver (Tools::run_context_rotation_pass) rides
        // this SAME existing tick instead of a new thread/timer (same
        // "reuse an existing tick" approach kGitConfigWatchTickStride
        // follows): every 5th tick = ~10 s. Usage is flushed at each turn
        // end (UsageIngest), and the bar is "never more than one
        // turn over the threshold" -- a turn is far longer than 10 s, so
        // this cadence cannot be the reason a session overshoots. In
        // manual-tick test mode it runs on EVERY requested tick instead.
        constexpr std::size_t kContextRotationTickStride = 5;
        // The daemon closes a still-"running" row whose recorded process is
        // proven gone every 150 ticks (kTranscriptDrainInterval 2 s -> about 5 min; also on the first tick, right
        // after the startup adopt/reconcile). One bounded batch per pass (kStaleRunningRowsBatch), see LaunchPreflight.hpp.
        constexpr std::size_t kStaleRunningRowsTickStride = 150;

        // ------------------------------------------------------------------
        // The STARTUP ADOPT pass, the I/O half (the decision is Orchestrator::classify_startup_adopt). Runs in
        // Server::create on the raw startup `db`, inside the dashboard-only reconcile guard, BEFORE
        // reconcile_runner_sessions: a row whose host answers is never flipped, so it never reaches the
        // terminate_recorded_session_processes loop and is never R-resumed.
        struct AdoptedAgentHost
        {
            std::string session_id;
            std::shared_ptr<Orchestrator::AgentHostClient> client;
            std::uint64_t replay_bytes = 0;
        };
        struct AgentHostAdoptPass
        {
            std::vector<AdoptedAgentHost> adopted;
            std::vector<std::string> keep_running; // reconcile_runner_sessions' still-running list: the host-owned rows
            std::vector<std::pair<std::string, std::uint64_t>> attached_elsewhere; // (session id, attached pid)
        };

        // The one transcript note an adopted row gets. Called only from Server::create, before the transport serves:
        // no dispatch mutex exists to hold, so the write-queue round trip here is off-dispatch (Exempt entry in
        // tests/dispatch_unlock_lint_test.cpp).
        [[nodiscard]] std::expected<void, Error> append_startup_adopt_note(
            Storage::WriteQueue& write_queue, const std::string& session_id, const std::string& note)
        {
            const nlohmann::json line{{"type", "kaarne_context_note"}, {"phase", "startup_adopt"}, {"text", note}};
            auto persisted = write_queue
                                 .submit([&session_id, &line](Storage::Database& db) {
                                     return Storage::append_transcript_event(db, session_id, line.dump() + "\n");
                                 })
                                 .get();
            if (!persisted)
            {
                return std::unexpected(persisted.error());
            }
            return {};
        }

        // A session whose agent host is gone: its spool may hold bytes past the row's cursor. They go into the
        // transcript (append_transcript_event, ≤1 MiB per event) together with the cursor in ONE transaction, then
        // the spool is deleted and the host columns cleared -- the row is a plain stdio row from here
        // on. A read/write failure keeps the spool (nothing deleted that was not persisted).
        void ingest_dead_agent_host_spool(Storage::Database& db, const Storage::RunningHostSession& row, std::string_view why)
        {
            constexpr std::size_t kIngestPieceBytes = 1024 * 1024;
            const std::filesystem::path spool_dir = Orchestrator::agent_host_spool_dir();
            const auto acked = static_cast<std::uint64_t>(std::max<std::int64_t>(0, row.host.host_acked_offset));
            auto tail = Orchestrator::read_agent_host_spool_tail(spool_dir, row.session_id, acked);
            if (!tail)
            {
                kaarne::append_server_log_line("agent-host dead-spool-read-failed session=" + row.session_id + " message=" + tail.error() +
                    " (spool kept)");
                return;
            }
            if (tail->gap > 0)
            {
                kaarne::append_server_log_line("agent-host dead-spool-gap session=" + row.session_id + " cursor=" + std::to_string(acked) +
                    " oldestRetained=" + std::to_string(tail->start) + " lostBytes=" + std::to_string(tail->gap));
            }
            if (!tail->bytes.empty())
            {
                auto ingested = Storage::retry_on_busy([&]() -> std::expected<void, Error> {
                    auto txn = Storage::Transaction::begin(db);
                    if (!txn)
                    {
                        return std::unexpected(txn.error());
                    }
                    for (std::size_t at = 0; at < tail->bytes.size(); at += kIngestPieceBytes)
                    {
                        const std::string_view piece = std::string_view(tail->bytes).substr(at, kIngestPieceBytes);
                        if (auto appended = Storage::append_transcript_event(db, row.session_id, piece); !appended)
                        {
                            return std::unexpected(appended.error());
                        }
                    }
                    if (auto moved = Storage::advance_agent_session_host_offset(
                            db, row.session_id, row.host.host_pipe, static_cast<std::int64_t>(tail->end));
                        !moved)
                    {
                        return std::unexpected(moved.error());
                    }
                    return txn->commit();
                });
                if (!ingested)
                {
                    kaarne::append_server_log_line("agent-host dead-spool-ingest-failed session=" + row.session_id + " message=" +
                        ingested.error().message + " (spool kept)");
                    return;
                }
            }
            std::vector<std::string> failed;
            const std::size_t removed = Orchestrator::remove_agent_host_spool(spool_dir, row.session_id, &failed);
            if (auto cleared = Storage::retry_on_busy([&]() { return Storage::clear_agent_session_host(db, row.session_id); }); !cleared)
            {
                kaarne::append_server_log_line("agent-host dead-columns-clear-failed session=" + row.session_id + " message=" + cleared.error().message);
            }
            std::string failed_text;
            for (const auto& name : failed)
            {
                failed_text += (failed_text.empty() ? "" : ",") + name;
            }
            kaarne::append_server_log_line("agent-host dead session=" + row.session_id + " hostPid=" + std::to_string(*row.host.host_pid) +
                " reason=" + std::string(why) + " ingested=" + std::to_string(tail->bytes.size()) + " from=" + std::to_string(tail->start) +
                " spoolFilesRemoved=" + std::to_string(removed) + (failed_text.empty() ? "" : " removeFailed=" + failed_text));
        }

        [[nodiscard]] AgentHostAdoptPass run_agent_host_adopt_pass(Storage::Database& db)
        {
            AgentHostAdoptPass pass;
            auto rows = Storage::retry_on_busy([&db]() { return Storage::list_running_host_sessions(db, "local"); });
            if (!rows)
            {
                kaarne::append_server_log_line("agent-host adopt pass: listing host rows failed: " + rows.error().message);
                return pass;
            }
            for (const auto& row : *rows)
            {
                const auto& host = row.host;
                const auto live_token = Platform::start_token(*host.host_pid);
                const bool identity = host.host_start_time.has_value() && live_token.has_value()
                    && *live_token == static_cast<unsigned long long>(*host.host_start_time);
                Orchestrator::AgentHostClient::AttachResult attached;
                Orchestrator::StartupAdoptDecision decision = Orchestrator::StartupAdoptDecision::HostDead;
                if (identity)
                {
                    bool retried = false;
                    for (;;)
                    {
                        Orchestrator::AgentHostClient::AttachRequest request;
                        request.session_id = row.session_id;
                        request.pipe = host.host_pipe;
                        request.token = host.host_token;
                        request.acked_offset = static_cast<std::uint64_t>(std::max<std::int64_t>(0, host.host_acked_offset));
                        request.persist_token = [&db, &row](const std::string& new_token) -> std::expected<void, Error> {
                            auto written = Storage::retry_on_busy(
                                [&]() { return Storage::set_agent_session_host_token(db, row.session_id, row.host.host_pipe, new_token); });
                            if (!written)
                            {
                                return std::unexpected(written.error());
                            }
                            if (!*written)
                            {
                                return std::unexpected(Error{.code = 0, .message = "the row no longer names this host"});
                            }
                            return {};
                        };
                        attached = Orchestrator::AgentHostClient::attach(request);
                        const bool attached_alive = attached.hello == Orchestrator::AgentHostHello::RefusedAttached && attached.attached_pid != 0
                            && Platform::process_listed(static_cast<long long>(attached.attached_pid));
                        decision = Orchestrator::classify_startup_adopt(true, attached.hello, attached_alive, retried);
                        if (decision != Orchestrator::StartupAdoptDecision::RetryAttached)
                        {
                            break;
                        }
                        // Row F with a dead attached client: the host drops it at the pipe break -- one retry.
                        retried = true;
                        kaarne::append_server_log_line("agent-host adopt retry session=" + row.session_id + " attachedPid=" +
                            std::to_string(attached.attached_pid) + " (not alive) in 2 s");
                        std::this_thread::sleep_for(std::chrono::seconds(2));
                    }
                }
                kaarne::append_server_log_line("agent-host adopt session=" + row.session_id + " hostPid=" + std::to_string(*host.host_pid) +
                    " decision=" + std::string(Orchestrator::startup_adopt_decision_name(decision)) +
                    (identity ? " hello=" + std::string(Orchestrator::agent_host_hello_name(attached.hello)) : std::string(" hello=skipped")) +
                    (attached.message.empty() ? std::string() : " message=" + attached.message));
                switch (decision)
                {
                case Orchestrator::StartupAdoptDecision::Adopt:
                    pass.keep_running.push_back(row.session_id);
                    pass.adopted.push_back(AdoptedAgentHost{.session_id = row.session_id,
                        .client = attached.client,
                        .replay_bytes = attached.spool_end - std::min(attached.spool_end, attached.read_offset)});
                    break;
                case Orchestrator::StartupAdoptDecision::AttachedElsewhere:
                case Orchestrator::StartupAdoptDecision::RetryAttached:
                    // Row F: another live client holds the host. Never R-resume (it would twin the conversation).
                    pass.keep_running.push_back(row.session_id);
                    pass.attached_elsewhere.emplace_back(row.session_id, attached.attached_pid);
                    kaarne::append_server_log_line("agent-host adopt refused session=" + row.session_id + " reason=attached pid=" +
                        std::to_string(attached.attached_pid) + " -- row left running, not resumed");
                    break;
                case Orchestrator::StartupAdoptDecision::ForeignHost:
                    // Alive (pid + start time match) but not provably ours (token refused, unreachable, another
                    // refusal): nothing is touched, AND the row is kept 'running' -- never flipped, so neither the
                    // terminate_recorded_session_processes loop (it would kill the child this host still owns) nor
                    // startup resume (a twin of a live conversation) can reach it, even with no os_pid to check. Once the
                    // host exits (idle TTL) the next start sees HostDead and ingests its spool.
                    pass.keep_running.push_back(row.session_id);
                    kaarne::append_server_log_line("agent-host adopt foreign session=" + row.session_id + " hostPid=" +
                        std::to_string(*host.host_pid) + " -- host alive, not provably ours: row left running, not flipped, terminated or resumed");
                    break;
                case Orchestrator::StartupAdoptDecision::HostDead:
                    ingest_dead_agent_host_spool(db, row, live_token ? "start-token-mismatch" : "host-gone");
                    break;
                }
            }
            return pass;
        }

    } // namespace

    // A session still
    // awaiting external_session_id capture (external_session_id_pending_
    // capture_) can have its stdout drained by run_transcript_drain's own
    // Tools::drain_and_reap_sessions call below before any client's GET
    // .../events connection gets a chance — whoever drains AgentProcess's
    // own live pipe first (read_output() is destructive, ProcessSupervisor.
    // hpp's own contract) persists an ordinary transcript row, but only the
    // SSE route's own drain ever scans what it drains for the "system"/
    // "init" line, so a chunk Tools::drain_and_reap_sessions drains first
    // has its external_session_id lost for good, not just delayed (the
    // actual mechanism behind a resume route's own "no external session id
    // recorded" 400 once ordinary request latency stretches past
    // kTranscriptDrainInterval under load).
    //
    // This function does not read_output() the
    // live pipe itself (the same shape the launch/resume/interrupt routes'
    // own eager drain used before it was reworked away — see
    // Server.hpp's own comment on capture_external_session_id_from_chunk
    // for that half of the story). That shape would regress:
    // competing with an ACTIVELY OPEN GET .../events connection's own
    // multi-tick drain of a large backlog for the SAME process's
    // pipe could let this thread's own Tools::drain_and_reap_sessions call
    // (right after, same tick) reap the process out from under that
    // still-open connection mid-drain — tripping the UNRELATED gap-marker
    // heuristic above (`kaarne_relay_gap`, keyed on "the registry lost this
    // process without anything explicit closing it") and corrupting that
    // that connection's byte-for-byte reassembly, a strictly worse failure mode
    // than the one this function exists to fix. It never
    // touches the live pipe at all: it re-reads whatever's ALREADY
    // COMMITTED for each pending-capture session (Storage::
    // read_transcript_events, since=0 — pending-capture sessions are
    // new/short-lived, so a full re-scan each tick is bounded, not a
    // hot-path concern) and scans THOSE rows' bodies for the init line,
    // regardless of which drain path originally persisted them. Whoever
    // wins the race to drain the live pipe, this still finds the bytes on
    // its very next tick once they land in the database — closing the
    // SAME race, with zero interference with anyone else's read_output()
    // call. Ordered AFTER Tools::drain_and_reap_sessions in
    // run_transcript_drain (not before) so anything THAT call just
    // persisted this very tick is already visible here too.
    void Server::capture_pending_external_ids_from_persisted_rows(
        Storage::Database& db, Storage::WriteQueue& write_queue, std::unordered_set<std::string>& pending_capture)
    {
        if (pending_capture.empty())
        {
            return;
        }

        // Same line-split-then-parse shape capture_external_session_id_
        // from_chunk uses (this file's ApiRoutes.cpp twin) — one persisted
        // row can itself contain several NDJSON lines (a single drain
        // tick's whole chunk), not just one. A small lambda (not a free
        // function) so it can return the first match found across BOTH
        // nested loops (rows, then lines within a row) via a single
        // `return`, rather than a goto or a found-flag threaded through
        // two loop levels.
        const auto scan_rows_for_init_id = [](const std::vector<Storage::TranscriptEventRow>& rows) -> std::string {
            for (const auto& row : rows)
            {
                std::size_t line_start = 0;
                while (line_start <= row.body.size())
                {
                    const std::size_t newline = row.body.find('\n', line_start);
                    const std::size_t line_end = newline == std::string::npos ? row.body.size() : newline;
                    const std::string line = row.body.substr(line_start, line_end - line_start);
                    line_start = newline == std::string::npos ? row.body.size() + 1 : newline + 1;
                    if (line.empty())
                    {
                        continue;
                    }
                    // The shared parser (Mcp/ExternalSessionId.hpp) -- Claude init or Codex thread id.
                    if (const auto id = external_session_id_from_line(line); !id.empty())
                    {
                        return id;
                    }
                }
            }
            return {};
        };

        // Snapshot: the loop body erases from `pending_capture` as a side
        // effect (found) — iterating a std::unordered_set while erasing
        // from it is undefined behavior.
        const std::vector<std::string> ids(pending_capture.begin(), pending_capture.end());
        for (const auto& session_id : ids)
        {
            auto rows = Storage::read_transcript_events(db, session_id, 0);
            if (!rows.has_value())
            {
                continue;
            }
            const std::string external_id = scan_rows_for_init_id(*rows);
            if (external_id.empty())
            {
                continue;
            }
            // Same fire-and-forget post() + mandatory on_error shape as
            // capture_external_session_id_from_chunk (ApiRoutes.cpp) —
            // this IS a genuinely best-effort attach (a session that
            // raced its way to a mismatched id somehow just means resume
            // won't work for it, not that anything else breaks).
            write_queue.post(
                [session_id, external_id](Storage::Database& write_db) {
                    return Storage::update_agent_session(
                        write_db, session_id, Storage::AgentSessionUpdate{.external_session_id = external_id});
                },
                [session_id](const Error& error) {
                    write_lifecycle_log(
                        "agent-session-external-id-attach-failed session=" + session_id + " code=" + std::to_string(error.code)
                        + " message=" + error.message);
                });
            pending_capture.erase(session_id);
        }
    }

    namespace
    {
        // The identity a job row records as its owner, and the check the boot
        // reconcile and the hold make against it (pid + start token, never a pid alone).
        [[nodiscard]] Storage::JobOwner this_process_job_owner()
        {
            return Storage::JobOwner{.pid = static_cast<std::int64_t>(Platform::current_pid()),
                                     .start_token = static_cast<std::int64_t>(Platform::current_start_token())};
        }

        [[nodiscard]] bool job_owner_alive(std::int64_t pid, std::int64_t start_token)
        {
            return pid > 0 && Platform::is_same_process_alive(pid, static_cast<unsigned long long>(start_token));
        }

        using JobLog = void (*)(std::string_view);

        // TaskRegistry's lifecycle listener: the start row and the summary row of an index /
        // ingest / embed run, POSTED to the WriteQueue (the listener runs on a tool handler's thread, possibly
        // under dispatch_mutex_, or on a worker: it must never wait). A task with no kind (older tests) has no row.
        void post_task_job_row(Storage::WriteQueue& queue, const Storage::JobOwner& owner, JobLog log, const Tasks::TaskLifecycleEvent& event)
        {
            const auto& progress = event.progress;
            if (progress.kind.empty())
            {
                return;
            }
            Storage::JobTaskStart start{
                .job_id = event.task_id,
                .kind = progress.kind,
                .description = progress.description,
                .repo = progress.repo,
                .created_by = progress.creator_principal_id ? "principal:" + std::to_string(*progress.creator_principal_id) : std::string("operator"),
                .started_at = progress.started_at,
                .files_total = static_cast<std::int64_t>(progress.files_total),
                .owner = owner,
            };
            const auto on_error = [log, id = event.task_id](const Error& error) { log("job-row: task " + id + " not recorded: " + error.message); };
            try
            {
                if (event.kind == Tasks::TaskLifecycleEvent::Kind::Started)
                {
                    queue.post([start = std::move(start)](Storage::Database& db) { return Storage::record_task_job_start(db, start); }, on_error);
                    return;
                }
                Storage::JobTaskSummary summary;
                summary.start = std::move(start);
                switch (progress.status)
                {
                case Tasks::TaskStatus::Completed:
                    summary.status = "done";
                    summary.outcome = "completed";
                    break;
                case Tasks::TaskStatus::CompletedWithWarnings:
                    summary.status = "done";
                    summary.outcome = "completed_with_warnings";
                    break;
                case Tasks::TaskStatus::CompletedWithErrors:
                    summary.status = "done";
                    summary.outcome = "completed_with_errors";
                    break;
                case Tasks::TaskStatus::Cancelled:
                    summary.status = "cancelled";
                    summary.outcome = "cancelled";
                    break;
                case Tasks::TaskStatus::Failed:
                case Tasks::TaskStatus::Working:
                    summary.status = "failed";
                    summary.outcome = "failed";
                    break;
                }
                summary.finished_at = progress.finished_at;
                summary.files_processed = static_cast<std::int64_t>(progress.files_processed);
                summary.files_skipped = static_cast<std::int64_t>(progress.files_skipped);
                summary.files_warned = static_cast<std::int64_t>(progress.files_warned);
                summary.files_errored = static_cast<std::int64_t>(progress.files_errored);
                summary.warnings = progress.warnings;
                summary.errors = progress.errors;
                queue.post([summary = std::move(summary)](Storage::Database& db) { return Storage::record_task_job_summary(db, summary); }, on_error);
            }
            catch (const std::exception& error)
            {
                // WriteQueue::post refuses the writer thread itself (std::logic_error); a row is never worth a crash.
                log("job-row: task " + event.task_id + " not recorded: " + std::string(error.what()));
            }
        }

        // The verified database copy a runner job takes before its first writing phase. The same
        // two steps backup_before_migration (PeriodicBackup.cpp) takes: an online backup into a .tmp beside the
        // final name, integrity_check on the copy, then the rename. kaarne.db.pre-job-<job id>.bak in the backup
        // dir: a name neither the periodic prune nor the pre-migration prune ever deletes. No file copy exists for
        // an in-memory database or a server backend: "" (logged), and the job goes on.
        [[nodiscard]] std::expected<std::string, Error> take_job_backup(const std::string& database_path, bool server_backend, JobLog log,
                                                                       const std::string& job_id)
        {
            if (server_backend || database_path.empty() || database_path == ":memory:")
            {
                log("job " + job_id + ": no database file to copy before its first write (" +
                    (server_backend ? std::string("server backend: keep an external backup") : std::string("in-memory database")) + ")");
                return std::string{};
            }
            const std::filesystem::path dir = path_from_utf8(Orchestrator::resolve_backup_settings(database_path).dir);
            std::error_code ec;
            std::filesystem::create_directories(dir, ec);
            if (ec)
            {
                return std::unexpected(Error{.code = 0, .message = "could not create the backup dir \"" + utf8_string(dir) + "\": " + ec.message()});
            }
            const std::filesystem::path destination = dir / ("kaarne.db.pre-job-" + job_id + ".bak");
            if (std::filesystem::exists(destination, ec))
            {
                return utf8_string(destination); // taken by an earlier run of this job; verified when it was made
            }
            const std::filesystem::path partial = dir / ("kaarne.db.pre-job-" + job_id + ".bak.tmp");
            const auto discard = [&partial] {
                std::error_code remove_ec;
                std::filesystem::remove(partial, remove_ec);
            };
            discard();
            if (auto copied = Storage::online_backup(database_path, utf8_string(partial)); !copied)
            {
                discard();
                return std::unexpected(Error{.code = copied.error().code, .message = "database copy: " + copied.error().message});
            }
            if (auto verified = Storage::check_backup_integrity(partial); !verified)
            {
                discard();
                return std::unexpected(Error{.code = verified.error().code, .message = "integrity_check failed on the copy: " + verified.error().message});
            }
            std::filesystem::rename(partial, destination, ec);
            if (ec)
            {
                discard();
                return std::unexpected(Error{.code = 0, .message = "could not name the copy \"" + utf8_string(destination) + "\": " + ec.message()});
            }
            log("job " + job_id + ": database copied to " + utf8_string(destination));
            return utf8_string(destination);
        }

        // JobRunner's hold hook: the in-memory hold of this process (TaskRegistry, atomic with
        // create_task), then a live index / ingest run of one of the repos in ANOTHER Kaarne process (its start row,
        // owner alive). JobRunner calls it with the job row already in a holding state, so a run that starts after
        // that commit sees the row and refuses; a refusal releases what this call took. Called from JobRunner::confirm
        // / resume (JobRoutes.cpp opens unlock_dispatch_for_slow_io around them) and restore_holds (Server::create,
        // before the transport serves) -- never under dispatch_mutex_.
        [[nodiscard]] std::optional<std::string> hold_repos_for_job(Tasks::TaskRegistry& registry, Storage::WriteQueue& queue,
                                                                    const std::string& job_id, const std::vector<std::string>& repos)
        {
            if (auto held = registry.try_hold_repos(job_id, repos))
            {
                return held;
            }
            auto live = queue.submit([repos](Storage::Database& db) { return Storage::find_live_task_for_repos(db, repos, job_owner_alive); }).get();
            if (!live || *live)
            {
                registry.release_holds(job_id);
                return live ? **live : "an unreadable job table (" + live.error().message + ")";
            }
            return std::nullopt;
        }

        // The last check before a queued index / ingest run touches its repo, on the worker thread:
        // a task create_task already refused (held_by) is skipped; then the job table is read, so a runner job of
        // ANOTHER Kaarne process that holds the repo refuses the run too (the row is the hold of record). A read
        // that fails lets the run go, logged -- the same answer as before this check existed.
        [[nodiscard]] bool refused_by_job_hold(Storage::WriteQueue* queue, Tasks::TaskRegistry* registry, const std::string& task_id,
                                               const std::string& repo, JobLog log)
        {
            if (registry == nullptr)
            {
                return false;
            }
            if (const auto progress = registry->get(task_id); progress && !progress->held_by.empty())
            {
                return true;
            }
            if (queue == nullptr || repo.empty())
            {
                return false;
            }
            auto holder = queue->submit([repo](Storage::Database& db) { return Storage::find_job_holding_repo(db, repo); }).get();
            if (!holder)
            {
                log("job-hold: could not read the job table before task " + task_id + " (" + repo + "): " + holder.error().message);
                return false;
            }
            if (!*holder)
            {
                return false;
            }
            registry->mark_failed(task_id, "job " + **holder + " in progress: repo " + repo + " is held until it ends");
            return true;
        }

        // An index worker's job threw (std::bad_alloc under memory
        // exhaustion, or anything else). The unwind already released every dispatch_mutex_ lock the job took; this
        // fails the job's task row (else it would read "running" forever) and names the cause, best-effort -- a
        // second allocation failure here is swallowed and the worker goes on to its next job.
        void note_index_job_exception(
            Tasks::TaskRegistry* registry, const std::string& task_id, const char* worker, const char* what, JobLog log)
        {
            try
            {
                log(std::string(worker) + " job threw: " + what + " -- job failed, worker continues" +
                                            (task_id.empty() ? std::string() : " task=" + task_id));
                if (registry != nullptr && !task_id.empty())
                {
                    registry->mark_failed(task_id, std::string("the job threw: ") + what);
                }
            }
            catch (...)
            {
            }
        }
    } // namespace

    namespace
    {
        // The real sources of the commit watchdog the hang watchdog's sampling thread ticks.
        // Everything here runs OFF dispatch_mutex_ and off the write queue: the machine numbers are OS calls, and the owner
        // lookup reads the session_process census on its OWN short-lived read-only connection (never the daemon's), and only
        // while the machine is over 90 % commit and at most once a minute. A failure of any one read leaves that field
        // "unknown"; it never silences the line.
        constexpr std::size_t kCommitWatchAncestorDepth = 8;

        [[nodiscard]] std::string path_basename(const std::string& image)
        {
            const auto slash = image.find_last_of("\\/");
            return slash == std::string::npos ? image : image.substr(slash + 1);
        }

        void fill_commit_owners(const std::string& database_path, std::vector<CommitWatchProcess>& processes)
        {
            if (processes.empty())
            {
                return;
            }
            // One process-table read: pid -> parent, so a process the census does not list itself is attributed through
            // its nearest recorded ancestor (a hand-run `node` under a session's Bash).
            std::unordered_map<long long, long long> parent_of;
            for (const auto& info : Platform::snapshot_processes(/*details=*/false))
            {
                parent_of[info.pid] = info.parent_pid;
            }
            std::vector<std::vector<long long>> chains; // per process: itself, then its ancestors
            std::vector<Storage::ProcessIdentityKey> keys;
            std::unordered_map<long long, std::int64_t> token_of;
            for (const auto& process : processes)
            {
                std::vector<long long> chain{process.pid};
                for (std::size_t depth = 0; depth < kCommitWatchAncestorDepth; ++depth)
                {
                    const auto parent = parent_of.find(chain.back());
                    if (parent == parent_of.end() || parent->second <= 4
                        || std::find(chain.begin(), chain.end(), parent->second) != chain.end())
                    {
                        break;
                    }
                    chain.push_back(parent->second);
                }
                for (const long long pid : chain)
                {
                    if (token_of.contains(pid))
                    {
                        continue;
                    }
                    if (const auto token = Platform::start_token(pid))
                    {
                        token_of[pid] = static_cast<std::int64_t>(*token);
                        keys.push_back(Storage::ProcessIdentityKey{.pid = pid, .start_time = static_cast<std::int64_t>(*token)});
                    }
                }
                chains.push_back(std::move(chain));
            }

            std::unordered_map<long long, std::string> session_of; // pid -> session id (identity-matched rows only)
            if (!database_path.empty() && database_path != ":memory:")
            {
                if (auto db = Storage::Database::open_read_only(database_path))
                {
                    if (auto rows = Storage::find_session_processes_by_identity(*db, keys))
                    {
                        for (const auto& row : *rows)
                        {
                            if (const auto token = token_of.find(row.pid); token != token_of.end() && token->second == row.start_time)
                            {
                                session_of.emplace(row.pid, row.session_id);
                            }
                        }
                    }
                }
            }

            // Build jobs: the registry's live job-object members, one lookup per distinct image name in play.
            std::unordered_map<long long, std::string> job_of;
            std::unordered_set<std::string> looked_up;
            for (const auto& chain : chains)
            {
                for (const long long pid : chain)
                {
                    const auto info = Platform::query_process(pid, /*want_command_line=*/false);
                    if (!info)
                    {
                        continue;
                    }
                    const std::string name = path_basename(info->image);
                    if (name.empty() || !looked_up.insert(name).second)
                    {
                        continue;
                    }
                    for (auto& [member_pid, job_id] : Orchestrator::BuildJobRegistry::instance().map_test_process_pids_to_job_ids(name))
                    {
                        job_of.emplace(member_pid, std::move(job_id));
                    }
                }
            }

            for (std::size_t i = 0; i < processes.size(); ++i)
            {
                for (const long long pid : chains[i])
                {
                    if (const auto session = session_of.find(pid); session != session_of.end())
                    {
                        processes[i].owner_kind = "session";
                        processes[i].owner_id = session->second;
                        break;
                    }
                    if (const auto job = job_of.find(pid); job != job_of.end())
                    {
                        processes[i].owner_kind = "buildJob";
                        processes[i].owner_id = job->second;
                        break;
                    }
                }
            }
        }

        [[nodiscard]] std::shared_ptr<CommitWatchdog> make_commit_watchdog(std::string database_path)
        {
            CommitWatchdog::Sources sources;
            sources.charge = [] { return Platform::system_commit(); };
            sources.sink = [](const std::string& line) { Storage::append_lock_trace_log(line); };
            sources.top_processes = [database_path = std::move(database_path)](std::size_t count) {
                std::vector<CommitWatchProcess> out;
                for (const auto& top : Platform::top_process_commits(count))
                {
                    CommitWatchProcess process;
                    process.pid = top.pid;
                    process.commit_bytes = top.commit_bytes;
                    if (const auto info = Platform::query_process(top.pid, /*want_command_line=*/true))
                    {
                        process.image = info->image;
                        process.command_line = Tools::redact_process_command_line(info->command_line);
                        process.started_at = Platform::format_start_token(info->start_token);
                    }
                    out.push_back(std::move(process));
                }
                fill_commit_owners(database_path, out);
                return out;
            };
            return std::make_shared<CommitWatchdog>(std::move(sources), CommitWatchLog::process_wide());
        }
    } // namespace

    std::expected<Server, Error> Server::create(std::optional<std::string_view> database_path)
    {
        return database_path
            ? create(Storage::StorageConfig{.backend = "sqlite", .target = std::string(*database_path)})
            : create_with_storage(std::nullopt);
    }

    std::expected<Server, Error> Server::create(const Storage::StorageConfig& storage_override)
    {
        return create_with_storage(storage_override);
    }

    std::expected<Server, Error> Server::create_with_storage(std::optional<Storage::StorageConfig> storage_override)
    {
        // An explicit StorageConfig (the test seam) bypasses path resolution.
        // Otherwise use the existing resolution precedence:
        // resolve_database_path's own doc comment for the full
        // reasoning — KAARNE_REPO_ROOT is the shared repo a session was
        // bound into (checked first); KAARNE_PROJECT_ROOT is Kaarne's own,
        // client-agnostic "what am I working in" signal (meant to be set
        // explicitly by a future `kaarne-init` step, not read ambiently),
        // kept as a fallback for .mcp.json files written before the two-var
        // split; CLAUDE_PROJECT_DIR is a Claude-Code-specific nicety, not
        // part of the MCP spec, kept as a fallback for anyone who hasn't run
        // kaarne-init yet; kDefaultDatabasePath is the last resort.
        // A PRIVATE KAARNE_HOME (set, and
        // not the default <profile>/.kaarne) owns its database ahead of
        // KAARNE_PROJECT_ROOT/CLAUDE_PROJECT_DIR; only an explicit KAARNE_REPO_ROOT
        // still beats it -- resolve_database_path_from_env (ProjectRoot.hpp).
        // Only a SQLite target is a filesystem path. A server
        // backend's target is a DSN (e.g. "host=... port=... dbname=..."); used as a path, it made the
        // ingest connection below create a 0-byte SQLite file named after the DSN in the cwd, and fed
        // the DSN to the secret store, backup, reap and census paths. Such a target resolves to the
        // "no local database file" value an in-memory SQLite target already has, so every
        // path-derived consumer takes its existing no-file branch. The main connection still opens
        // through the override (open_storage below).
        const bool server_backend_target = storage_override && storage_override->backend != "sqlite";
        const DatabasePathResolution resolved_database = storage_override
            ? DatabasePathResolution{server_backend_target ? std::string(":memory:") : storage_override->target, "override"}
            : resolve_database_path_from_env(kDefaultDatabasePath);
        const std::string& database_path = resolved_database.path;
        // What may be logged for the target. The override's target is a DSN for a server
        // backend: log backend + a credential-free form only (Storage::storage_target_for_log);
        // the resolved (non-override) path is a plain filesystem path.
        const std::string loggable_target = storage_override ? Storage::storage_target_for_log(*storage_override) : database_path;
        if (storage_override)
        {
            // The provider-key store a
            // server backend uses is resolved against the instance root (the database path's own order:
            // KAARNE_REPO_ROOT > private KAARNE_HOME > KAARNE_PROJECT_ROOT > CLAUDE_PROJECT_DIR), not the
            // cwd -- the line names the directory so an operator can see where it looks (the
            // directory only: the file name would put the word the DSN-redaction check forbids in the log).
            write_lifecycle_log("db backend=" + storage_override->backend + " target=" + loggable_target
                                + " source=" + resolved_database.source
                                + (server_backend_target
                                          ? " local-file=none (a DSN is never a path: no ingest connection, provider keys under "
                                              + utf8_string(local_secret_store_for_database(database_path).path.parent_path())
                                              + ", command-only backup, no reap/census/hang-watchdog)"
                                          : std::string{}));
        }
        else
        {
            write_lifecycle_log("db path=" + database_path + " source=" + resolved_database.source);
        }

        // sqlite3_open_v2 creates the database *file* but not intermediate
        // directories — create .kaarne/ first. A failure here (e.g. no write
        // permission) isn't treated as fatal on its own; Database::create
        // below will surface a clear error when it can't open the file in a
        // directory that doesn't exist anyway, which is more informative
        // than failing on the mkdir step itself. Skipped for ":memory:" —
        // there's no parent directory to create, and create_directories
        // would (harmlessly) try to create a directory literally named
        // ":memory:" relative to cwd otherwise.
        if ((!storage_override || storage_override->backend == "sqlite") && database_path != ":memory:")
        {
            // path_from_utf8, not the narrow std::filesystem::path
            // constructor: database_path is UTF-8 (resolve_database_path's
            // own fix), and the narrow constructor
            // decodes using the native/ANSI codepage on Windows — decoding
            // UTF-8 bytes that way would mangle the path.
            std::error_code ec;
            std::filesystem::create_directories(path_from_utf8(database_path).parent_path(), ec);
        }

        // db-open/schema timing for the
        // one-line `startup` fact every nested kaarne.exe now reports —
        // Schema.cpp's ensure_schema on a large DB is a suspect for
        // startup stalls, with no way to confirm or refute it
        // per-process. Unconditional (not threshold-
        // gated like the sqlite-write-hold/dispatch_mutex long-wait lines) —
        // exactly one line per process lifetime, cheap regardless of value.
        // config.json (credentials/tokens) -- loud warning if an existing one is group/world accessible.
        // The database does the same inside Database::create. Never a refusal.
        warn_if_secret_file_loose(Orchestrator::kaarne_home_dir() / "config.json", "config.json");
        const auto db_open_started_at = std::chrono::steady_clock::now();
        auto db = storage_override
            ? Storage::open_storage(*storage_override, Storage::ConnectionRole::Writer)
            : Storage::Database::create(database_path);
        if (!db)
        {
            return std::unexpected(make_internal_error("failed to open storage database: " + db.error().message));
        }
        const auto db_open_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                     std::chrono::steady_clock::now() - db_open_started_at)
                                     .count();

        // A copy before any schema step; refuses rather than migrate without one.
        if (auto copied = Storage::backup_before_migration(*db, database_path, [&database_path] {
                return path_from_utf8(Orchestrator::resolve_backup_settings(database_path).dir);
            });
            !copied)
        {
            return std::unexpected(make_internal_error("refusing to migrate the storage schema: " + copied.error().message));
        }

        const auto schema_started_at = std::chrono::steady_clock::now();
        if (auto schema = Storage::ensure_schema(*db); !schema)
        {
            return std::unexpected(make_internal_error("failed to initialize storage schema: " + schema.error().message));
        }
        const auto schema_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                    std::chrono::steady_clock::now() - schema_started_at)
                                    .count();
        // has_valid_http_port_env() is cheap (getenv + std::from_chars) and
        // already re-read ad hoc elsewhere in this function for the same
        // "am I the dashboard/HTTP process" signal (CRITICAL GUARD 2/
        // is_dashboard_process below) — Storage::current_transport() makes
        // the identical check, duplicated per that function's own comment,
        // so this line does not need to guess ahead of guard 2's own later
        // read.
        // The db-path is on this line so a `startup` line found in ANY
        // server.log -- production or a test gate's own temp root -- is
        // enough on its own to prove which database that process opened,
        // no separate lookup needed. `loggable_target` is a plain filesystem
        // path (":memory:" or a .kaarne/kaarne.db under some root) or, for a
        // server backend, the credential-free form -- never the raw DSN.
        Storage::append_lock_trace_log(
            "startup pid=" + std::to_string(Storage::current_process_id()) + " transport=" + Storage::current_transport()
            + " db-open ms=" + std::to_string(db_open_ms) + " schema ms=" + std::to_string(schema_ms)
            + " db-path=" + loggable_target
            // job-object membership, parent and breakaway of THIS process, so a kill of
            // an unattributed daemon can at least be placed.
            + " " + startup_job_fields());
        // today's implicit "local" runner
        // convention (AgentSessionStore's own `runner` column), made an
        // honest first-class row. Idempotent — safe on every startup,
        // same contract as ensure_schema itself. This
        // once routed through a startup-scoped
        // WriteQueue in INLINE mode (this runs before Server/its own
        // write_queue_ exists, and WriteQueue was then a thin
        // retry_on_busy wrapper with no thread of its own).
        // WriteQueue now
        // OWNS its Database (moved in) and spins up a real writer jthread
        // — neither is appropriate here: `db` still needs to be the SAME,
        // still-owned-by-this-function object a few lines below (moved
        // into `Server server(std::move(*db), ...)`), and spinning up a
        // whole thread just to run one startup statement on a
        // single-threaded startup path (nothing else touches `*db` yet)
        // would be pure overhead. `Storage::retry_on_busy` directly is the
        // right-sized tool for this narrow, already-single-threaded
        // window — same BUSY-retry protection, no ownership conflict.
        if (auto server_runner = Storage::retry_on_busy([&db]() { return Storage::ensure_server_runner(*db); }); !server_runner)
        {
            return std::unexpected(make_internal_error("failed to seed the server's own runner row: " + server_runner.error().message));
        }

        // The phantom-"running"-forever bug: a LOCAL
        // session's `agent_session` row never got reconciled anywhere, so a
        // kaarned restart (or an external process kill) left it status=
        // 'running' permanently — nothing else in the codebase can ever
        // move it off that value, and orchestrator(action="stop") refuses
        // it forever (AgentSessionRegistry::stop() only checks its own
        // in-memory registry, wiped by the very restart that orphaned the
        // row). Storage::reconcile_runner_sessions already exists and is
        // already correct — the remote-runner reconnect route just below
        // (POST /api/runners/me/reconcile) already relies on it — it was
        // simply never called for the local runner.
        //
        // Deliberately "local" here, NOT *server_runner above: every
        // locally-spawned session's own `runner` column is hardcoded to
        // the literal string "local" by both call sites that ever create
        // one (ToolsOrchestrator.cpp's handle_orchestrator_launch_action
        // and ApiRoutes.cpp's POST /api/agent-sessions) — ensure_server_
        // runner's generated 'server'-kind runner id is a DIFFERENT id
        // that no agent_session row's `runner` column is ever actually set
        // to. Passing *server_runner here would compile, look plausible, and match
        // zero rows — which is almost certainly why this exact bug
        // survived several earlier "fixed" attempts.
        //
        // Empty still-running list: at this exact point in Server::create,
        // THIS process's own Server/AgentSessionRegistry haven't been
        // constructed yet, so nothing from a previous lifetime of *this same
        // process* can possibly be alive here. That is NOT the same as "nothing else on the machine
        // can be alive" — the bug the guards below fix was exactly this call
        // running in every plain, non-nested stdio kaarne.exe (a bare `claude`
        // CLI session with no KAARNE_AGENT_SESSION_ID and no KAARNE_HTTP_PORT),
        // each one flipping every OTHER genuinely-running local session's row
        // to 'exited' out from under it, several of which had a live os_pid
        // the whole time. Two guards now, not one:
        //
        // CRITICAL GUARD 1: skipped entirely when KAARNE_AGENT_SESSION_ID is
        // set — that means THIS Server::create() call is a NESTED
        // per-session stdio kaarne.exe (spawned by orchestrator(launch)),
        // not the main dashboard/lead process, and it opens the exact SAME
        // shared database file. Without this guard, every new orchestrator-
        // launched session's own startup would immediately flip every
        // OTHER currently-live local session on the board to 'exited' out
        // from under it — a much worse regression than the bug being
        // fixed. Read once here, ahead of `server.own_agent_session_id_ =`
        // below, since `server` doesn't exist yet at this point.
        //
        // CRITICAL GUARD 2: skipped entirely unless
        // has_valid_http_port_env() — the SAME KAARNE_HTTP_PORT-based
        // is_dashboard_process signal the periodic-backup/worktree-reap
        // threads below already gate on — is true. This is the actual fix:
        // a bare stdio `claude` CLI process (no HTTP port, no per-session
        // id) now never runs this pass at all. Only the ONE real
        // dashboard/HTTP process ever reconciles the local runner's rows.
        // Re-read directly here (has_valid_http_port_env() is cheap —
        // getenv + std::from_chars) rather than hoisting the `is_dashboard_
        // process` local declared further below, same ad-hoc-env-var-reread
        // style own_agent_session_id_env itself already uses.
        //
        // LIVENESS GUARD (belt-and-suspenders even inside the
        // dashboard process): passed through as reconcile_runner_sessions'
        // own `check_local_pid_liveness` argument below — a candidate row
        // whose os_pid is confirmed still alive (win32_process_is_alive) is
        // left 'running' rather than flipped, so a real bug in the
        // dashboard's own bookkeeping (e.g. a session missing from a future
        // still-running list) can't mass-exit a live session either.
        const auto own_agent_session_id_env = brand_env("AGENT_SESSION_ID");
        // Every session id reconcile_
        // runner_sessions below actually flips from 'running' to 'exited'
        // (a session that belonged to a PRIOR kaarned process lifetime,
        // per that call's own return-value comment, Storage/
        // AgentSessionStore.hpp). Captured here, OUTSIDE the `if`'s
        // success/failure branches, so it survives to the worktree-reap
        // hook below `Server server(...)` construction — the reconcile
        // call itself has to run against the raw `db` local (Server
        // doesn't exist yet), but the cleanup needs a real Server to call
        // try_cleanup_worktree on.
        std::vector<std::string> reconciled_exited_session_ids;
        // The adopt pass (run_agent_host_adopt_pass, above) runs first, on the
        // same single-threaded startup `db`, under the same two guards. Its keep_running list is the host-owned
        // exclusion handed to reconcile_runner_sessions as "still running": an adopted row, or one another live
        // daemon holds (row F), is never flipped -- so the pid-reuse flip, the terminate_recorded_session_processes
        // loop and the tier-R resume below can never reach a row whose host is alive and ours.
        AgentHostAdoptPass agent_host_adopt;
        if (!own_agent_session_id_env && has_valid_http_port_env())
        {
            agent_host_adopt = run_agent_host_adopt_pass(*db);
            // Same Storage::retry_on_busy reasoning as ensure_server_runner
            // above — still single-
            // threaded startup, still no reason to construct an owning,
            // thread-spawning WriteQueue just to run one statement.
            //
            // check_local_pid_liveness=true: this call site
            // is now gated to the dashboard/HTTP process alone (see the
            // guard comment above), so a recorded os_pid is meaningful to
            // check on THIS machine — never passed for the remote-runner
            // reconcile route (ApiRoutes.cpp), where os_pid would name a
            // process on a different host entirely.
            if (auto reconciled = Storage::retry_on_busy([&db, &agent_host_adopt]() {
                    return Storage::reconcile_runner_sessions(
                        *db, "local", agent_host_adopt.keep_running, /*check_local_pid_liveness=*/true);
                });
                !reconciled)
            {
                // Non-fatal — same tier as the ingest_db_ second-connection
                // open a few lines below: an unexpected, late environment
                // problem, not a reason to refuse to start the whole server
                // over a best-effort cleanup pass. Worst case, some
                // orphaned rows keep lying "running" a while longer, same
                // as without the cleanup pass.
                write_lifecycle_log(
                    "startup local-session reconciliation failed, orphaned 'running' rows may persist: " +
                    reconciled.error().message);
            }
            else
            {
                reconciled_exited_session_ids = std::move(*reconciled);
            }

            // STARTUP RECONCILE — the
            // build_job analogue of the local-session reconcile just
            // above, gated by the exact SAME two guards (this whole `if`
            // block): a 'running' build_job row can survive a kaarned
            // restart with nobody left tracking its subprocess (see
            // Storage::reconcile_build_jobs_at_startup's own header
            // comment, BuildJobStore.hpp, for the full pid+image
            // classification this performs — orphaned, never re-run,
            // never killed). Same Storage::retry_on_busy tier as
            // reconcile_runner_sessions above — still single-threaded
            // startup, no WriteQueue needed yet.
            if (auto reconciled_jobs = Storage::retry_on_busy([&db]() { return Storage::reconcile_build_jobs_at_startup(*db); });
                !reconciled_jobs)
            {
                // Non-fatal, same tier as the local-session reconcile
                // failure just above — a best-effort startup cleanup pass,
                // not a reason to refuse to start the whole server.
                write_lifecycle_log(
                    "startup build-job reconciliation failed, stale 'running' rows may persist: " + reconciled_jobs.error().message);
            }

            // STARTUP RECONCILE -- the job table's analogue: a 'running' job row whose
            // owner process (pid + start token) is gone becomes 'interrupted' (a runner job resumes from its recorded
            // phase; a TaskRegistry run is history). A row another live Kaarne process still runs is left alone.
            // Same guards, same retry_on_busy tier, same non-fatal stance as the build-job reconcile above.
            if (auto interrupted = Storage::retry_on_busy([&db]() { return Storage::close_interrupted_jobs(*db, job_owner_alive); });
                !interrupted)
            {
                write_lifecycle_log("startup job reconciliation failed, stale 'running' job rows may persist: " + interrupted.error().message);
            }
            else if (!interrupted->empty())
            {
                write_lifecycle_log("startup job reconciliation: " + std::to_string(interrupted->size()) + " job(s) left running by a stopped process marked interrupted");
            }
        }

        // Env-root migration: a preset-writing process that only ever saw
        // KAARNE_BUILD_ROOT/KAARNE_CACHE_ROOT/KAARNE_WORKTREES_ROOT in ONE
        // shell's environment silently fell back to ~/.kaarne for every
        // OTHER process (CLion, a nested daemon, this very daemon started
        // from a service) that never inherited it. One-time (per root,
        // naturally idempotent — see RootsConfig::migrate_env_roots_to_
        // config_once's own doc comment) copy of any currently-set env
        // root into config.json so it becomes visible to every process
        // from here on, not just this one. Unconditional — unlike the
        // build-presets block just below, this has nothing to do with
        // which project's checkout this process is for, and is equally
        // correct for a nested per-session daemon (a no-op there once the
        // primary daemon has already migrated, since config.json already
        // has the key by then).
        (void)Orchestrator::migrate_env_roots_to_config_once();

        // The daemon's own project root
        // (wherever KAARNE_PROJECT_ROOT points, e.g. a developer's own
        // C:\Projects\app checkout) never goes through Orchestrator::
        // provision_worktree (that only ever runs for orchestrator-created
        // worktrees) — see Orchestrator::write_build_presets_for_checkout's
        // own doc comment (Worktree.hpp) for the gap this closes: without
        // it, the ONE checkout an operator's IDE actually opens never gets
        // a CMakeUserPresets.json or a kaarne-build.bat/.sh, ever, unless
        // someone remembers to run `kaarne --write-build-presets` by hand.
        // Only KAARNE_PROJECT_ROOT being known counts — not
        // KAARNE_REPO_ROOT (the shared repo a session's DATABASE is bound
        // to, which can legitimately differ from the directory this
        // process's own IDE would open) and not CLAUDE_PROJECT_DIR
        // (Claude-Code-specific, meaningless for "the daemon's own
        // checkout"). Absent entirely (e.g. a bare `kaarne.exe` run with no
        // kaarne-init ever done) falls into the final `else if` below as a
        // silent no-op, not a logged skip — there's no checkout to speak of
        // yet, same as every other KAARNE_PROJECT_ROOT-gated feature in this
        // codebase. Every failure (no BuildProfile detected, a write error)
        // collapses to ONE log line and startup continues exactly as it
        // would have before this block existed — "never fail the launch,"
        // same posture write_cmake_user_presets/BuildProfile resolution
        // already follow everywhere else in this codebase.
        //
        // This self-heal step used to run for ANY process with no
        // KAARNE_AGENT_SESSION_ID, which a test binary's own Server::create()
        // call satisfies just as well as the real daemon does: if the shell
        // that launched kaarne_tests.exe happened to still have a developer's
        // real KAARNE_PROJECT_ROOT=C:\Projects\app in its ambient environment
        // (true for a developer's normal shells), this line clobbered
        // the real checkout's
        // CMakeUserPresets.json/kaarne-build.bat/.sh from inside a test
        // process. Three more conditions now required together, ALL of
        // which the real daemon satisfies and NO test process ever does —
        // same "dashboard/HTTP process" signal CRITICAL GUARD 2 above (and
        // the periodic-backup/worktree-reap threads further down this
        // function) already gate on, re-read directly here rather than
        // hoisting a shared local, same ad-hoc-env-var-reread style
        // own_agent_session_id_env itself already uses:
        //   - database_path != ":memory:" — every Server::create() call in
        //     this entire test suite opens ":memory:"; the real daemon
        //     never does (Storage/DatabasePath.hpp's own resolution always
        //     names a real file).
        //   - has_valid_http_port_env() — a bare stdio `claude` CLI process
        //     (no HTTP port) is not the dashboard/HTTP process either, and
        //     neither is a test binary.
        //   - KAARNE_TEST_ROOT absent — the doctest-global env-isolation
        //     guard's own documented marker (tests/support/
        //     env_isolation_guard.hpp)
        //     — belt-and-suspenders: even a hypothetical future test that
        //     DOES open a file-backed db and DOES set KAARNE_HTTP_PORT must
        //     still never self-heal a real checkout's presets while running
        //     under declared test isolation.
        // One log line on every branch (run or skipped, and why) so a
        // startup log always says which of the four outcomes happened —
        // "silent no-op" above refers only to the pre-existing "KAARNE_
        // PROJECT_ROOT itself unset" case, which stays silent (nothing to
        // report skipping).
        if (own_agent_session_id_env)
        {
            write_lifecycle_log(
                "startup build-presets write skipped: nested per-session process (KAARNE_AGENT_SESSION_ID set) — its "
                "own checkout is a worktree, already provisioned at creation");
        }
        else if (database_path == ":memory:")
        {
            write_lifecycle_log(
                "startup build-presets write skipped: in-memory database — never the real daemon");
        }
        else if (!has_valid_http_port_env())
        {
            write_lifecycle_log(
                "startup build-presets write skipped: not the dashboard/HTTP process (no valid KAARNE_HTTP_PORT)");
        }
        else if (auto test_root_guard = brand_env("TEST_ROOT"); test_root_guard && !test_root_guard->empty())
        {
            write_lifecycle_log(
                "startup build-presets write skipped: KAARNE_TEST_ROOT is set — declared test-isolated environment, "
                "never self-heal a real checkout's build presets under test isolation");
        }
        else if (auto project_root = brand_env("PROJECT_ROOT"); project_root && !project_root->empty())
        {
            if (auto written = Orchestrator::write_build_presets_for_checkout(std::filesystem::path(*project_root)); !written)
            {
                write_lifecycle_log("startup build-presets write skipped: " + written.error().message);
            }
            else
            {
                write_lifecycle_log("startup build-presets write: regenerated CMakeUserPresets.json/kaarne-build.bat/.sh for " + *project_root);
            }
        }

        const auto secrets = local_secret_store_for_database(database_path);
        auto initial_embedding = build_embedding_snapshot(*db, secrets);

        // override ensure_schema's
        // shared 5000ms default with the WRITER's own shorter per-attempt
        // budget, right before `db` is moved into write_queue_ (below,
        // Server's constructor) and never read through any other path
        // again. Deliberately placed AFTER ensure_server_runner/reconcile_
        // runner_sessions/build_embedding_snapshot above, which still ran
        // their own Storage::retry_on_busy calls (default max_attempts=3)
        // against the ORIGINAL 5000ms timeout — this override only ever
        // touches the connection that becomes write_queue_'s own db_, not
        // any startup-time behavior. Same "log and keep going" posture as
        // ingest_db_'s own busy_timeout pragma (this file, ensure_ingest_db_
        // started): a failed override just leaves the connection at
        // ensure_schema's already-safe 5000ms default, not fatal.
        if (auto writer_busy_timeout =
                db->set_busy_timeout(Storage::kWriterBusyTimeoutMs);
            !writer_busy_timeout)
        {
            write_lifecycle_log(
                "writer busy_timeout override failed, keeping ensure_schema's 5000ms default: " + writer_busy_timeout.error().message);
        }
        Server server(std::move(*db), std::move(initial_embedding));
        // Captured here rather than queried back out of sqlite later —
        // /api/status reports the path db() was actually
        // opened at, and this is the one place that string exists.
        server.database_path_ = database_path;
        if (server_backend_target)
        {
            server.database_target_ = loggable_target; // credential-free (storage_target_for_log above)
        }
        // Every TaskRegistry run (index, ingest, embed) leaves a start row and a summary
        // row in the job table; the runner of phased jobs. Both capture heap-stable pointers and values only.
        {
            const Storage::JobOwner owner = this_process_job_owner();
            const JobLog log = &Server::write_lifecycle_log;
            server.task_registry_->set_lifecycle_listener(
                [queue = server.write_queue_.get(), owner, log](const Tasks::TaskLifecycleEvent& event) { post_task_job_row(*queue, owner, log, event); });
            Storage::JobRunnerHooks hooks;
            hooks.owner = owner;
            hooks.log = [log](std::string_view line) { log("job-runner: " + std::string(line)); };
            hooks.hold = [registry = server.task_registry_.get(), queue = server.write_queue_.get()](
                             const std::string& job_id, const std::vector<std::string>& repos) {
                return hold_repos_for_job(*registry, *queue, job_id, repos);
            };
            hooks.release = [registry = server.task_registry_.get()](const std::string& job_id) { registry->release_holds(job_id); };
            hooks.backup = [database_path = std::string(database_path), server_backend = server_backend_target, log](const std::string& job_id) {
                return take_job_backup(database_path, server_backend, log, job_id);
            };
            server.job_runner_ = std::make_unique<Storage::JobRunner>(*server.write_queue_, std::move(hooks));
            // Only the process that runs and releases jobs re-takes their in-memory holds: the dashboard process, the
            // one whose boot reconcile above closed them (same two guards). Any other Kaarne process (a session's
            // stdio sidecar) never releases a hold, so it relies on the job table instead (the index tool and the
            // workers read it) -- an in-memory copy there would outlive the job.
            if (!own_agent_session_id_env && has_valid_http_port_env())
            {
                if (auto held = server.job_runner_->restore_holds(); !held)
                {
                    write_lifecycle_log("job-runner: could not re-take the holds of unfinished jobs: " + held.error().message);
                }
                else if (*held > 0)
                {
                    write_lifecycle_log("job-runner: " + std::to_string(*held) + " unfinished job(s) hold their repos again");
                }
            }
        }
        server.own_agent_session_id_ = own_agent_session_id_env;
        // Read alongside
        // own_agent_session_id_env just above, same "env vars don't change
        // mid-process" reasoning. Both are nullopt for the daemon itself
        // (nothing set these two on ITS OWN environment — see Process
        // Supervisor.cpp's own scrub for KAARNE_HTTP_PORT/BIND, and the
        // conspicuous ABSENCE of these two names from that scrub list: they
        // are a distinct, never-scrubbed pair, deliberately not the
        // transport selector those three control) and for any process launched by a build that
        // did not set them. Only meaningful when own_agent_session_id_env
        // is ALSO set, but harmless to read unconditionally — Server::
        // tool_deps() is what actually decides whether to use these.
        server.nested_daemon_url_ = brand_env("DAEMON_URL");
        server.nested_daemon_token_ = brand_env("DAEMON_TOKEN");
        // Captured BEFORE the sidecar fallback below
        // can fill either value in, purely so the single consolidated log
        // line at the end of this block can say which channel actually
        // supplied the coordinates (env vs. sidecar vs. neither), not just
        // whether they ended up present.
        const bool daemon_coords_from_env = server.nested_daemon_url_.has_value() && server.nested_daemon_token_.has_value();

        // No separate "startup env agent_session_id=... daemon_url=...
        // daemon_token=..." probe line is written here: the consolidated
        // `daemon-coords source=` line below carries the same "did this
        // nested process find its coordinates, and from where" fact (does a
        // nested per-session kaarne.exe's own OS process environment actually
        // carry what the daemon's env_overrides set on the `claude` CLI
        // process it spawned), and one process lifetime does not need both.
        //
        // The sidecar fallback channel: only ever consulted
        // for a genuinely nested per-session process (own_agent_session_id_
        // env present) that came up short on one or both env vars above —
        // a daemon process itself (own_agent_session_id_env absent) has no
        // sidecar to read and no use for one (it computes its own
        // http_bind_/daemon_proxy_token_ directly). Fills in only
        // whichever of the two the environment didn't already provide,
        // never overwrites an env-sourced value that IS present.
        // Captured alongside the two values
        // themselves so the consolidated log line below can report WHICH
        // of the two candidate sidecar paths (cwd-first, project-root
        // fallback — read_daemon_sidecar's own comment) actually supplied
        // them, without printing the token itself.
        std::string sidecar_path_used;
        std::string sidecar_via_used; // cwd | project-root | home ("" for an explicit override path)
        // set when KAARNE_DAEMON_SIDECAR=off
        // actually suppressed discovery, purely so the log line below can
        // say `reason=sidecar-disabled` instead of a bare `source=none`
        // that would otherwise look identical to "no sidecar existed."
        bool sidecar_disabled = false;
        if (own_agent_session_id_env && (!server.nested_daemon_url_ || !server.nested_daemon_token_))
        {
            const SidecarConfig sidecar_config = parse_daemon_sidecar_mode(brand_env("DAEMON_SIDECAR"));
            DaemonSidecar sidecar;
            if (sidecar_config.mode == SidecarMode::Disabled)
            {
                sidecar_disabled = true;
            }
            else if (sidecar_config.mode == SidecarMode::Override)
            {
                sidecar = read_daemon_sidecar_at(std::filesystem::path(sidecar_config.override_path));
            }
            else
            {
                sidecar = read_daemon_sidecar(brand_env("PROJECT_ROOT"));
            }
            if (sidecar.url || sidecar.token)
            {
                if (!server.nested_daemon_url_ && sidecar.url)
                {
                    server.nested_daemon_url_ = sidecar.url;
                }
                if (!server.nested_daemon_token_ && sidecar.token)
                {
                    server.nested_daemon_token_ = sidecar.token;
                }
                sidecar_path_used = sidecar.path;
                sidecar_via_used = sidecar.via;
                // This branch writes no log line of its own: the consolidated
                // `daemon-coords source=sidecar ...` line below already
                // reports exactly this outcome (source == "sidecar" IS
                // "recovered from the sidecar").
            }
        }

        // The ONE line to
        // grep for, so checking whether a redeployed session actually
        // found its daemon coordinates is `grep daemon-coords kaarne-
        // server.log`, not a probe. Only meaningful for a genuinely nested
        // per-session process (own_agent_session_id_env present) — the
        // daemon itself never "finds" these two values this way at all
        // (its own http_bind_/daemon_proxy_token_ are generated further
        // below, after run_http actually binds a port), so this is skipped
        // for it entirely rather than printing a misleading "source=none".
        if (own_agent_session_id_env)
        {
            const bool daemon_coords_present = server.nested_daemon_url_.has_value() && server.nested_daemon_token_.has_value();
            const std::string source = daemon_coords_from_env ? "env" : (daemon_coords_present ? "sidecar" : "none");
            // path=<...> only ever set for
            // source=sidecar (env never touches a file at all); never the
            // token, just which of the two candidate files answered.
            const std::string path_suffix =
                source == "sidecar" && !sidecar_path_used.empty()
                    ? " path=" + sidecar_path_used + (sidecar_via_used.empty() ? "" : " via=" + sidecar_via_used)
                    : "";
            // Only ever attached to
            // source=none: KAARNE_DAEMON_SIDECAR=off with env silent means
            // discovery was deliberately skipped, not merely unlucky (no
            // file existing). source=env/sidecar never carries it — env
            // winning while sidecar is off is plumbing working as
            // documented, not something worth flagging.
            const std::string reason_suffix =
                source == "none" && sidecar_disabled ? " reason=sidecar-disabled" : "";
            write_lifecycle_log(
                "daemon-coords source=" + source + " url=" + server.nested_daemon_url_.value_or("<none>") + path_suffix
                + reason_suffix);
        }

        // ingest_db_'s own dedicated
        // second connection to the same file — see its Server.hpp comment
        // for the full "why a second connection is safe" reasoning.
        // Skipped for ":memory:" for the same reason the backup thread
        // below skips it (a second ":memory:" connection is a distinct,
        // empty database, not a second handle onto this one) — ingest
        // routes fall back to db()-under-dispatch_mutex_ in that case
        // (HttpServer.cpp's route handlers). A real-file open failure
        // here is logged, not fatal: Server::create() already proved this
        // exact path openable a few lines above (db itself), so a
        // failure here is an unexpected, late environment change (e.g.
        // permissions), not something worth refusing to start the whole
        // server over — ingest just falls back to the same locked path.
        if (database_path != ":memory:")
        {
            auto ingest_db = Storage::Database::create(database_path);
            if (ingest_db)
            {
                // Never routed through ensure_schema (that already ran
                // once, above, against db() — migrations are schema DDL,
                // a once-per-process-startup concern, not a per-
                // connection one) — same "own PRAGMA busy_timeout, same
                // value as Schema.cpp's" pattern PeriodicBackup.cpp's
                // online_backup already established for its own second
                // connection to this same file.
                if (auto busy_timeout = ingest_db->set_busy_timeout(5000); !busy_timeout)
                {
                    write_lifecycle_log(
                        "ingest_db_ busy_timeout pragma failed, ingest routes will fall back to db()/dispatch_mutex_: " +
                        busy_timeout.error().message);
                }
                else
                {
                    server.ingest_db_ = std::move(*ingest_db);
                }
            }
            else
            {
                write_lifecycle_log(
                    "ingest_db_ open failed, ingest routes will fall back to db()/dispatch_mutex_: " + ingest_db.error().message);
            }
        }

        // The work-board routes' read connections
        // (Server.hpp snapshot_reader_). After ensure_schema, so no reader ever
        // sees a database mid-migration; no connection opens here. A config
        // that cannot serve (":memory:", a server backend) yields a reader
        // that refuses, and the routes keep the writer-queue read.
        server.snapshot_reader_ = Storage::SnapshotReader::create(
            storage_override ? *storage_override : Storage::StorageConfig{.backend = "sqlite", .target = database_path});

        // Started here, not in the constructor (see Server.hpp's
        // backup_thread_ comment), specifically because database_path is only known
        // now. Skipped for ":memory:" — no real file exists to protect,
        // and Storage::run_periodic_backup opening a second ":memory:"
        // connection would silently back up an unrelated empty database
        // instead of doing nothing honestly.
        //
        // Dashboard process only: every spawned session's own nested
        // stdio kaarne.exe used to ALSO start this thread — N processes each
        // independently backing up the same large file hourly, the single
        // biggest lock holder (a read tx held across the
        // whole copy, starving other writers). KAARNE_HTTP_PORT is the
        // exact same env var main.cpp's own http_port_from_env() reads to
        // decide stdio-vs-HTTP transport — ProcessSupervisor.cpp
        // deliberately scrubs it from every spawned child specifically so
        // they boot stdio-only, which makes it the correct, already-
        // established signal for "is this the dashboard process" here too
        // (re-read directly rather than threaded through as a new
        // parameter, same ad-hoc-env-var style as own_agent_session_id_
        // two lines above). A non-dashboard process now never starts this
        // thread at all — logged once here so ".kaarne/server.log" still
        // shows why; the
        // dashboard's own thread logs each tick's outcome (PeriodicBackup.cpp).
        //
        // The startup local-session reconciliation call
        // further up this function re-reads has_valid_http_port_env()
        // directly for the exact same "is this the dashboard process" gate
        // rather than waiting for this local to come into scope — see that
        // call site's own guard comment.
        const bool is_dashboard_process = has_valid_http_port_env();

        // Same
        // is_dashboard_process gate as periodic backup just below (same
        // reasoning: only the ONE real dashboard/HTTP process should ever
        // hold this, not every nested per-session kaarne.exe). Generated
        // unconditionally on every dashboard startup (not lazily, on first
        // use) so it's already stable and ready before the very first
        // orchestrator(launch) call could ever hand it down to a child's
        // own environment — see Server::daemon_proxy_token_'s own comment
        // for the full reasoning and its "regenerated on restart" caveat.
        if (is_dashboard_process)
        {
            server.daemon_proxy_token_ = generate_daemon_proxy_token();
        }

        // Every file-backed Server gets the
        // schedule (the /api/storage/backup routes read it; "Back up now"
        // answers 503 while no thread runs); only the dashboard process runs
        // the thread. The interval is re-read from storage.backup.* at every
        // wake, so a Settings PUT applies without a restart.
        //
        // A server-backend Server
        // (database_path is ":memory:" -- a DSN is never a path) gets a
        // COMMAND-ONLY schedule: resolve_server_backup_settings never offers it
        // the built-in copy, so the thread only runs storage.backup.command on
        // the interval (and "Back up now" answers 409 no_backup_method while no
        // command is set). Its settings resolve against the instance root, so
        // the default dir is <instance dir>/backups, not the cwd. A ":memory:"
        // sqlite Server still gets nothing.
        if (database_path != ":memory:" || server_backend_target)
        {
            server.backup_database_path_ = server_backend_target ? std::string() : database_path;
            server.backup_settings_anchor_ = server_backend_target ? resolve_database_path_from_env(kDefaultDatabasePath).path : database_path;
            server.backup_server_backend_ = server_backend_target ? storage_override->backend : std::string();
            server.backup_scheduler_ = std::make_unique<Storage::BackupScheduler>(
                [anchor = server.backup_settings_anchor_, backend = server.backup_server_backend_]() -> std::chrono::seconds {
                    return std::chrono::minutes(resolve_server_backup_settings(anchor, backend).interval_minutes);
                });
            if (is_dashboard_process)
            {
                server.start_backup_service({});
                if (server_backend_target)
                {
                    write_lifecycle_log("periodic-backup started command-only: the " + storage_override->backend +
                                        " backend has no built-in copy; storage.backup.command runs on the interval when enabled");
                }
            }
            else
            {
                write_lifecycle_log("periodic-backup not started here: not the dashboard/HTTP process (no KAARNE_HTTP_PORT)");
            }
        }

        // Same gate as periodic backup just
        // above (dashboard/HTTP process only, real database file only):
        // see worktree_reap_thread_'s own Server.hpp comment for why this
        // is safe to start here despite running past this function's own
        // `return server;` below.
        // Every Server gets a scheduler
        // (the reap-settings PUT route notifies it); only the dashboard
        // process also runs the thread that waits on it.
        server.reap_scheduler_ = std::make_unique<ReapScheduler>(
            [] { return std::chrono::duration_cast<ReapScheduler::Clock::duration>(Orchestrator::reap_run_interval()); },
            std::chrono::duration_cast<ReapScheduler::Clock::duration>(kSessionReapFirstDelay),
            std::chrono::duration_cast<ReapScheduler::Clock::duration>(kSessionReapTickInterval));
        if (database_path != ":memory:" && is_dashboard_process)
        {
            // The run log, written through the WriteQueue.
            server.reap_run_sink_ = std::make_unique<WriteQueueReapRunSink>(*server.write_queue_, &Server::write_lifecycle_log);
            server.worktree_reap_thread_ = std::jthread(
                run_periodic_worktree_reap, database_path, server.reap_scheduler_.get(), server.build_census_state_.get(),
                server.reap_run_sink_.get());
        }
        else if (database_path != ":memory:")
        {
            write_lifecycle_log("worktree-reap not started here: not the dashboard/HTTP process (no KAARNE_HTTP_PORT)");
        }

        // The remote vector outbox pump,
        // same gate as worktree-reap just above (one daemon sends; a stdio or
        // test Server never does). It stays idle unless vector_store=remote.
        if (database_path != ":memory:" && is_dashboard_process)
        {
            server.remote_vector_sync_thread_ = std::jthread(Storage::run_remote_vector_sync, server.write_queue_.get(), Storage::kRemoteVectorSyncIdle);
        }

        // The content-profile guess for repos that never got one (every repo that
        // existed before schema v146), filled once in the background through the write queue; same gate as the threads
        // above (one daemon does it, a stdio or test Server never does). Root-level stats and one path listing per repo.
        if (database_path != ":memory:" && is_dashboard_process)
        {
            server.write_queue_->post(
                [](Storage::Database& db) -> std::expected<void, Error> {
                    auto filled = Build::backfill_content_profiles(db);
                    if (!filled)
                    {
                        return std::unexpected(filled.error());
                    }
                    write_lifecycle_log("content-profile-backfill filled=" + std::to_string(*filled));
                    return {};
                },
                [](const Error& error) { write_lifecycle_log("content-profile-backfill-failed message=" + error.message); },
                "content-profile backfill");
        }

        // Same gate as
        // periodic backup/worktree-reap above: see build_census_thread_'s
        // own Server.hpp comment for why this thread needs no database
        // connection at all yet is still gated identically (test-suite
        // thread-count hygiene, not a correctness requirement).
        if (database_path != ":memory:" && is_dashboard_process)
        {
            server.build_census_state_->database_path = database_path;
            // A floor breach asks the reap thread (started above, same gate) for a reclaim tick.
            server.build_census_state_->reclaim_trigger =
                server.worktree_reap_thread_.joinable() ? server.reap_scheduler_.get() : nullptr;
            server.build_census_thread_ = std::jthread(run_periodic_build_census_refresh, server.build_census_state_.get());

            // One
            // census summary line at startup, mirroring the one
            // run_periodic_worktree_reap now prints per tick, so the
            // daemon log has this surface from the very first line rather
            // than only after the first reap/census interval elapses.
            // The refresher thread just started above has not run its
            // first tick yet at this exact point, so this is always
            // 0 dirs/0 bytes today — an honest "not yet known," not a
            // fabricated number, same disclosure convention as every
            // other pre-first-tick PersistedBuildCensus read.
            {
                std::uint64_t total_bytes = 0;
                std::size_t entry_count = 0;
                {
                    const std::lock_guard<std::mutex> census_lock(server.build_census_state_->mutex);
                    if (server.build_census_state_->census)
                    {
                        entry_count = server.build_census_state_->census->entries.size();
                        for (const auto& entry : server.build_census_state_->census->entries)
                        {
                            total_bytes += entry.bytes;
                        }
                    }
                }
                write_lifecycle_log(
                    "build-census startup: " + std::to_string(entry_count) + " build dir(s), " + std::to_string(total_bytes)
                    + " bytes total (not yet refreshed)");
            }
        }
        else if (database_path != ":memory:")
        {
            write_lifecycle_log("build-census-refresh not started here: not the dashboard/HTTP process (no KAARNE_HTTP_PORT)");
        }

        // The hang watchdog, UNLIKE the three
        // threads just above: started for every process with a real
        // database file, dashboard AND nested stdio sidecar alike
        // (a sidecar's own dispatch_mutex_/write queue can wedge
        // exactly like the daemon's, and its own minidump belongs under
        // its own cwd-relative .kaarne, not the shared root's). Only
        // ":memory:" test servers skip it, same as periodic-backup/
        // worktree-reap/build-census's own no-real-file carve-out — a
        // watchdog for a database that doesn't exist would have nothing
        // to protect and no directory to write a dump into. is_dashboard_
        // process is passed through (not re-derived inside the thread) so
        // the http-pool saturation check only ever runs where an httplib::
        // Server actually exists to saturate.
        if (database_path != ":memory:")
        {
            server.hang_watchdog_thread_ = std::jthread(
                run_hang_watchdog_with_commit, server.dispatch_holder_.get(), server.write_queue_.get(), server.http_in_flight_.get(),
                is_dashboard_process, is_dashboard_process ? make_commit_watchdog(std::string(database_path)) : nullptr);
        }

        // The http daemon (a real database
        // file), or any process asked for the selftest, gets the lock-free
        // freeze trap. KAARNE_FREEZE_TRAP=0 is the kill switch. One per process.
        if (const bool freeze_selftest = FreezeTrap::selftest_requested();
            !FreezeTrap::disabled_by_env() && (freeze_selftest || (is_dashboard_process && database_path != ":memory:"))
            && FreezeTrap::claim_process_trap())
        {
            server.dispatch_holder_->attach_freeze_slot(FreezeSignals::kDispatchHolder);
            server.write_queue_->attach_freeze_slot(FreezeSignals::kWriterHolder);
            server.freeze_trap_ = FreezeTrap::start_process_trap();
            if (server.freeze_trap_ == nullptr)
            {
                server.dispatch_holder_->attach_freeze_slot(-1);
                server.write_queue_->attach_freeze_slot(-1);
                FreezeTrap::release_process_trap();
                write_lifecycle_log("freeze-trap NOT armed: freeze.log could not be opened");
            }
            else
            {
                write_lifecycle_log("freeze-trap armed path=\"" + utf8_string(server.freeze_trap_->log_path()) + "\"");
                if (freeze_selftest)
                {
                    write_lifecycle_log("freeze-trap selftest: holding dispatch_mutex for " + std::to_string(FreezeTrap::kSelftestHoldMs)
                        + " ms, starting in " + std::to_string(FreezeTrap::kSelftestDelayMs) + " ms");
                    server.freeze_trap_selftest_thread_ =
                        std::jthread([mutex = server.dispatch_mutex_.get(), holder = server.dispatch_holder_.get()](std::stop_token stop) {
                            for (long long slept = 0; slept < FreezeTrap::kSelftestDelayMs && !stop.stop_requested(); slept += 100)
                            {
                                std::this_thread::sleep_for(std::chrono::milliseconds(100));
                            }
                            if (stop.stop_requested())
                            {
                                return;
                            }
                            // Through a volatile pointer: never inlined, so the
                            // holder's stack always names the function.
                            void (*volatile hold)(std::stop_token, std::mutex*, Storage::ActivityMarker*) = &freeze_trap_selftest_hold;
                            hold(stop, mutex, holder);
                        });
                }
            }
        }

        // The startup-reconciliation hook:
        // every session id reconcile_runner_sessions flipped to 'exited'
        // above belonged to a PRIOR process lifetime whose in-memory
        // worktree_sessions_ map is long gone — without this, a daemon
        // restart between a session's worktree-create and its stop route
        // left that worktree's build/ (and, if unchanged, its whole
        // checkout) leaked forever, since nothing else was ever going to
        // revisit that session id again.
        // Bounded to exactly the ids reconciled THIS startup
        // (never a full-table scan — that's the periodic worktree_reap_
        // thread_'s own job) and run through the SAME try_cleanup_
        // worktree every route already uses, so this never becomes a
        // second, drifting implementation. force=false — the routine
        // policy applies here exactly like everywhere else (build/
        // always; the checkout only if unchanged).
        //
        // `server` is a plain local at this point — `return server;`
        // below is the ONLY thing that ever moves it out (Server::
        // Server(Server&&) is defaulted), and nothing else has a
        // reference to it yet, so calling a non-const member function on
        // it here is unremarkable. dispatch_mutex_ is still locked
        // explicitly: try_cleanup_worktree's own unlock_dispatch_for_
        // slow_io() unconditionally unlocks-then-relocks it, which is
        // only well-defined if something already holds it — true for
        // every OTHER caller (an authed() handler, or run_transcript_
        // drain's own ScopedMutexHoldTimer) but not automatically true
        // here, this early in startup, with no request/tick in flight.
        // Every adopted host joins THIS registry under its own row (the drain
        // tick / SSE drain then read the replay and the live output through the normal read_output -> persist path,
        // offset-with-chunk + ack), BEFORE the terminate loop below. One transcript note + one server.log line
        // each. No dispatch_mutex_ is held here (startup, nothing serves yet), so the note's .get() is safe.
        for (auto& adopted : agent_host_adopt.adopted)
        {
            std::shared_ptr<Orchestrator::SessionHarness> harness;
            if (auto row = Storage::get_agent_session(server.db(), adopted.session_id); row && row->has_value())
            {
                const std::string& key = (*row)->harness;
                if (auto made = Orchestrator::make_session_harness(key.empty() || key == "claude-code" ? std::string_view("claude_code") : std::string_view(key)); made)
                {
                    harness = std::move(*made);
                }
            }
            const long long host_pid = adopted.client->host_pid();
            const long long child_pid = adopted.client->child_pid();
            auto registered = server.agent_session_registry_->adopt_host(adopted.session_id, adopted.client, harness);
            adopted.client.reset(); // the registry's AgentProcess owns it now (or, on a refusal, it DETACHes here)
            if (!registered)
            {
                write_lifecycle_log("agent-host adopt-register-failed session=" + adopted.session_id + " message=" + registered.error().message);
                continue;
            }
            server.locally_spawned_session_ids_.insert(adopted.session_id);
            const std::string note = Orchestrator::startup_adopt_note(host_pid, child_pid, adopted.replay_bytes);
            auto persisted = append_startup_adopt_note(server.write_queue(), adopted.session_id, note);
            if (!persisted)
            {
                write_lifecycle_log("transcript-append-failed session=" + adopted.session_id + " reason=startup-adopt message=" + persisted.error().message);
            }
            write_lifecycle_log("adopted agent host session=" + adopted.session_id + " hostPid=" + std::to_string(host_pid) + " childPid=" +
                std::to_string(child_pid) + " replayed=" + std::to_string(adopted.replay_bytes));
        }
        server.agent_hosts_attached_elsewhere_ = std::move(agent_host_adopt.attached_elsewhere);

        if (!reconciled_exited_session_ids.empty())
        {
            // A session reconciled
            // here died while no daemon was watching it, so nothing ever ran
            // its reap-time recorded-snapshot kill: any Job-Object-tracked
            // orphan it left (a detached git fsmonitor--daemon, a gradle
            // daemon) is still alive, and this is the last point anything
            // will ever revisit this session id. Same helper `stop`/reap use
            // (Tools::terminate_recorded_session_processes): kills a
            // session_process row ONLY if its pid is still alive with the
            // EXACT recorded start time, never by name, never the never-kill
            // set. Run BEFORE try_cleanup_worktree below (a surviving orphan
            // holds files open in the worktree/build dir) and BEFORE taking
            // dispatch_mutex_ — the helper's WriteQueue .get() is then never
            // under that mutex (nullptr: nothing to release).
            for (const auto& reconciled_session_id : reconciled_exited_session_ids)
            {
                (void)Tools::terminate_recorded_session_processes(
                    server.write_queue(), reconciled_session_id, "startup-reconcile", /*dispatch_mutex_held_by_caller=*/nullptr);
            }

            const std::lock_guard<std::mutex> lock(*server.dispatch_mutex_);
            // A reconciled row
            // classify_startup_resume() answers Resume for is respawned under
            // the same row once run_http is serving (start_startup_resumes) --
            // so its worktree is NOT cleaned here (a refused resume cleans it
            // then). Every other row is cleaned exactly as before.
            const bool resume_enabled = Orchestrator::resolve_resume_agents_at_startup().value;
            for (const auto& reconciled_session_id : reconciled_exited_session_ids)
            {
                if (auto row = Storage::get_agent_session(server.db(), reconciled_session_id); row && row->has_value())
                {
                    const auto decision =
                        Orchestrator::classify_startup_resume(resume_enabled, (*row)->harness, (*row)->external_session_id);
                    write_lifecycle_log("startup-resume session=" + reconciled_session_id +
                        " decision=" + std::string(Orchestrator::startup_resume_decision_name(decision)));
                    if (decision == Orchestrator::StartupResumeDecision::Resume)
                    {
                        server.startup_resume_candidates_.push_back({.session_id = reconciled_session_id, .old_pid = (*row)->os_pid});
                        continue;
                    }
                }
                (void)server.try_cleanup_worktree(
                    reconciled_session_id, /*force=*/false, "startup_reconcile", /*keep_build_if_worktree_survives=*/true);
            }
        }

        // STARTUP RECONCILE EXTENSION — Storage::reconcile_build_jobs_at_startup
        // above (the raw pre-Server `db` local) only ever classifies
        // 'running' build_job rows; every 'queued' row is left untouched
        // there because rebuilding an in-memory scheduler's FIFO needs a
        // real Server (write_queue, the launcher-path/BuildProfile
        // machinery ToolsBuild.cpp's own run_build_job_in_background
        // needs) that doesn't exist yet at that point in this function.
        // `server` does now — see reconcile_queued_build_jobs_at_startup's
        // own ToolsBuild.hpp header comment for the full re-enqueue
        // behavior. Gated by the SAME two guards as the build-job
        // reconcile call above it (own_agent_session_id_env/has_valid_
        // http_port_env) — a nested per-session daemon has no build_job
        // rows of its own to reconcile, same reasoning as every other
        // call in that `if` block.
        if (!own_agent_session_id_env && has_valid_http_port_env())
        {
            Tools::reconcile_queued_build_jobs_at_startup(server.write_queue());
        }

        return server;
    }

    Server::Server(Storage::Database db, EmbeddingProviderHolder::Snapshot initial_embedding)
        // write_queue_
        // now owns `db` outright (moved straight in) and starts its own
        // writer jthread inside its constructor — see write_queue_'s own
        // Server.hpp comment for why eager construction here (rather than
        // a lazy ensure_write_queue_started()) is now both safe and
        // correct.
        //
        // kWriterRetryMaxAttempts pairs
        // with the busy_timeout override Server::create applied to `db`
        // just before this constructor — see WriteQueue.hpp's own
        // kWriterBusyTimeoutMs/kWriterRetryMaxAttempts comment for the
        // budget math. Every OTHER WriteQueue construction in the codebase
        // (every test) keeps the class's own default (3), unaffected.
        //
        // The writer's idle-maintenance pass reaps settled
        // delivery_attempt rows (accepted/retried/discarded only, at most
        // kDeliveryReapBatch per pass) -- on the writer thread and its own
        // connection, only when no foreground job is queued, no
        // dispatch_mutex_ or registry lock, no extra thread (WriteQueue.hpp
        // constructor comment). Pure Storage: the lambda captures nothing.
        : write_queue_(std::make_unique<Storage::WriteQueue>(
              std::move(db), Storage::kWriterRetryMaxAttempts,
              [](Storage::Database& connection) -> std::expected<void, Error> {
                  auto reaped = Storage::reap_delivery_attempts(connection, Storage::kDeliveryReapBatch);
                  if (!reaped)
                  {
                      return std::unexpected(reaped.error());
                  }
                  return {};
              })),
          embedding_holder_(std::make_unique<EmbeddingProviderHolder>()),
          task_registry_(std::make_unique<Tasks::TaskRegistry>()),
          session_registry_(std::make_unique<Sessions::IngestSessionRegistry>()),
          // write_queue_ is already constructed above (this
          // same member-initializer list, and declared earlier in
          // Server.hpp — reverse-destruction-order gives write_queue_ a
          // longer life than agent_session_registry_ too, so the pointer
          // this passes stays valid for this registry's whole lifetime),
          // so every session this Server starts()/restart()s from here on
          // gets a mailbox-backed, crash-recoverable FollowUpQueue instead
          // of the prior in-memory-only one.
          // AgentSessionRegistry's own constructor comment covers
          // why this is the ONLY production call site that needs to
          // change: every test that constructs `AgentSessionRegistry
          // registry;` directly keeps the original default (nullptr).
          agent_session_registry_(std::make_unique<Orchestrator::AgentSessionRegistry>(write_queue_.get())),
          dispatch_mutex_(std::make_unique<std::mutex>()),
          directory_queue_(std::make_unique<DirectoryQueueState>()),
          ingest_queue_(std::make_unique<IngestQueueState>()),
          start_time_(std::chrono::steady_clock::now())
    {
#if KAARNE_ENABLE_DEBUG_TOOLS
        debug_overrides_ = std::make_unique<Tools::Debug::OverrideStore>();
#endif
        // publish the registered tool names to the
        // Codex config writer (KaarneInitMcpJson.cpp sits below the registry in
        // the link graph, so it cannot call tool_registry() itself). Done
        // before anything else so no provisioning can run unseeded; the list
        // is a pure function of the registry, so every Server publishes the
        // same names (idempotent, mutex-guarded inside the setter).
        {
            std::vector<std::string> tool_names;
            for (const auto& tool : tool_registry()) tool_names.emplace_back(tool.name);
            set_codex_approved_tool_names(std::move(tool_names));
        }

        // generation 1 — whatever create() resolved at startup.
        (void)embedding_holder_->publish(std::move(initial_embedding));

#ifdef KAARNE_ENABLE_THREADING
        // One pool for the whole process, shared by every embed dispatch —
        // matches the concurrency Embeddings.cpp's ephemeral fallback pool
        // uses, so a standalone caller and Server behave the same way.
        // This is temporary. as threadix is planned to become Core and pulled fully here with lanes so that all of code can access it and use its lanes.. enable threading will simply disable threading and run the code inline.
        embedding_pool_ = std::make_unique<Threadix::Threadpool>(Threadix::TaskWorkerSpecs(Threadix::EThreadType::Async, 8));
        embedding_pool_->start();
#endif

        // Safe to start immediately (before Server reaches its final
        // address) — see ingest_worker_thread_'s own comment in Server.hpp:
        // this thread only ever touches ingest_queue_.get() (heap-stable,
        // captured here) until a job is actually popped, and jobs are only
        // pushed by enqueue_ingest_job at real call time, well after
        // construction completes.
        ingest_worker_thread_ = std::jthread(run_ingest_worker, ingest_queue_.get());
        // Same construction-safety reasoning as the ingest worker directly
        // above — idle until spawn_background_job actually enqueues.
        directory_worker_thread_ = std::jthread(run_directory_worker, directory_queue_.get());
        // Same construction-safety
        // reasoning as the two workers just above: idle (cv.wait) until
        // request_build_profile_refresh() actually enqueues a job, which
        // only ever happens from a route handler, well after construction.
        // write_queue_.get() is safe to hand out here for the same reason
        // hang_watchdog_thread_'s own Server.cpp comment gives for the
        // identical pointer: write_queue_ is constructed eagerly, above,
        // in this very constructor's init list, and is heap-stable
        // (unique_ptr) for the rest of this object's lifetime regardless
        // of any later move. Started unconditionally (not gated on
        // is_dashboard_process/a real database file the way worktree_
        // reap_thread_/build_census_thread_ are in Server::create()) —
        // GET /api/repos/:id is reachable from ANY process serving it,
        // including every api_routes_test.cpp :memory:-backed test
        // server, same reasoning directory_worker_thread_/ingest_worker_
        // thread_ just above are already unconditional for.
        build_profile_refresh_thread_ =
            std::jthread(run_build_profile_refresh_worker, build_profile_refresh_queue_.get(), write_queue_.get());
    }

    // Out-of-line: needs Threadix::Threadpool's complete definition to know
    // how to destroy embedding_pool_, which is only visible in this TU (see
    // the include above and the forward declaration in Server.hpp). The
    // move ctor/assign are here for the same reason — see Server.hpp.
    //
    // Requests cancellation of every still-running background task before
    // member destruction proceeds: background_threads_ is declared after
    // task_registry_ (destroyed first, in reverse declaration order), so
    // without this a bulk index_directory job in flight at stdin EOF would
    // block process exit until it ran to completion on its own instead of
    // winding down between files.
    //
    // The clean-shutdown pass: the rest of this body. A taskkill/Ctrl-C/
    // process-kill used to lose the last (up to kTranscriptDrainInterval, 2s) of
    // every live session's buffered output — run_transcript_drain's own
    // loop (above) just returns on stop_requested() with no final pass of
    // its own, and nothing else ever ran one either. Fixing that here,
    // rather than by reordering this class's member declarations (the
    // literal reading of "fix destructor ordering"), because the
    // declarations were never actually the hazard: this function's own
    // BODY runs to completion before ANY member starts auto-destructing,
    // so agent_session_registry_/dispatch_mutex_/db() are all still fully
    // alive here regardless of where they sit in the member list — the
    // real gap was that nothing in this body ever USED that fact.
    //
    // Sequencing matters and is deliberate:
    //   1. Stop + JOIN (not just request_stop) the three background
    //      threads that hold a raw pointer into db() — directory_worker_
    //      thread_/ingest_worker_thread_ (via each queued job's own db
    //      pointer) and transcript_drain_thread_ (Server::
    //      run_transcript_drain's own `db` parameter). db()'s single
    //      connection may never be touched by two threads at once
    //      (dispatch_mutex_'s own header comment) — closing it below while
    //      one of these could still be mid-access would be a real
    //      use-after-close hazard. Explicit join here, not left to each
    //      jthread's own destructor (which would only run AFTER this
    //      function returns, well after the final drain and close below
    //      already ran) — this is the actual ordering fix.
    //   2. backup_thread_ is deliberately left OUT of that early stop —
    //      per its own Server.hpp comment it opens an INDEPENDENT
    //      connection and never touches db()/dispatch_mutex_ at all, so
    //      there is no ordering hazard to fix, and its
    //      per-step stop_token check is deliberately left exactly
    //      as it is (not force a copy-in-progress to abort mid-step) — its
    //      ordinary jthread destructor, running later, does exactly that.
    //   3. worktree_reap_
    //      thread_/build_census_thread_ are stopped + joined explicitly
    //      too, right after step 1's group, even though — like
    //      backup_thread_ — neither touches db()/dispatch_mutex_. This is
    //      a DIFFERENT hazard from step 1's: both hold a raw pointer into
    //      build_census_state_ (Server.hpp), and belt-and-braces means not
    //      leaning on member-declaration order alone (build_census_state_
    //      is now declared before both threads specifically so reverse
    //      destruction joins them first even without this explicit call —
    //      see that declaration's own comment) to prevent a mid-tick
    //      refresher from dereferencing already-freed state during
    //      shutdown.
    //   3b. build_profile_refresh_
    //      thread_ stopped + joined here too, same group. A THIRD hazard,
    //      different again from 1's and 3's: it holds no raw pointer into
    //      Server state at all (build_profile_refresh_queue_.get() is used
    //      only while POPPING a job, never held across the scan), but it
    //      DOES call write_queue_->post() once its (possibly still in-
    //      flight, up to its own bounded deadline) scan finishes — that
    //      must happen before write_queue_->stop_and_drain() runs (well
    //      below, right before step 5's own explicit close), or the
    //      post() would land on a writer thread that's already stopped.
    //      Joining here, well before that point, makes it
    //      unconditionally safe: request_stop() only ever stops the NEXT
    //      wait, so a job already mid-scan runs to completion (bounded by
    //      resolve_build_profile_bounded's own deadline) before this join
    //      returns — a bounded shutdown delay, never a hang, and no UAF
    //      either way.
    //   4. The final drain: same lock discipline as every other
    //      dispatch_mutex_ holder (take it, do the DB reads/writes,
    //      release) — Tools::drain_and_reap_sessions (ToolsOrchestrator.cpp)
    //      is the SAME function the ordinary background drain tick already
    //      calls every kTranscriptDrainInterval, just given a budget that
    //      covers every live session in one pass (drain_and_reap_sessions's
    //      own `count = std::min(budget, ids.size())` means a budget of
    //      ids.size() sweeps everything in one call — there's no "next
    //      tick" left to lean on, and nothing is left to contend with
    //      dispatch_mutex_ for once step 1 above has already joined every
    //      other DB-touching thread).
    //   5. The explicit, logged close (Database::close_now()) —
    //      AFTER the drain, obviously, and only reachable once step 4's
    //      lock has been released.
    Server::~Server()
    {
        if (!task_registry_)
        {
            // Moved-from (Server(Server&&) leaves every unique_ptr member
            // of the source null) — nothing below is safe to touch, and
            // there is nothing real left to drain or close either way.
            return;
        }
#if KAARNE_ENABLE_DEBUG_TOOLS
        // This process IS its session when
        // own_agent_session_id_ is set (a spawned session's nested
        // kaarne.exe), so its end is the session's end -- clear the session's
        // debug overrides explicitly (leaf lock, nothing else touched).
        if (debug_overrides_ && own_agent_session_id_)
        {
            (void)debug_overrides_->clear_session(*own_agent_session_id_);
        }
#endif
        task_registry_->request_cancel_all();

        // hang_watchdog_thread_ stopped and
        // joined FIRST, in this same explicit group: unlike the three
        // threads right below it doesn't touch dispatch_mutex_/db() at
        // all, but it DOES read dispatch_holder_/write_queue_/
        // http_in_flight_ (all still alive at this point — only
        // task_registry_->request_cancel_all() above has run so far), and
        // this must not rely on declaration order
        // alone even though hang_watchdog_thread_ is ALSO declared last
        // (see its own Server.hpp comment) for exactly that belt-and-
        // braces reason.
        // The selftest holder (it may hold
        // dispatch_mutex_) and then the trap itself, before anything else.
        freeze_trap_selftest_thread_.request_stop();
        if (freeze_trap_selftest_thread_.joinable())
        {
            freeze_trap_selftest_thread_.join();
        }
        if (freeze_trap_ != nullptr)
        {
            freeze_trap_.reset();
            dispatch_holder_->attach_freeze_slot(-1);
            write_queue_->attach_freeze_slot(-1);
            FreezeTrap::release_process_trap();
        }

        // The push tick takes dispatch_mutex_ and reads db() -- stopped and joined before anything below.
        push_tick_thread_.request_stop();
        if (push_tick_thread_.joinable())
        {
            push_tick_thread_.join();
        }
        // The startup resume takes dispatch_mutex_ and drives the registry -- stopped (an in-flight
        // resume finishes) and joined before the shutdown drain below.
        startup_resume_thread_.request_stop();
        if (startup_resume_thread_.joinable())
        {
            startup_resume_thread_.join();
        }
        // Its thread takes dispatch_mutex_ and reads db() -- stopped and joined here too.
        if (memory_context_service_)
        {
            memory_context_service_->stop();
        }

        hang_watchdog_thread_.request_stop();
        if (hang_watchdog_thread_.joinable())
        {
            hang_watchdog_thread_.join();
        }

        directory_worker_thread_.request_stop();
        ingest_worker_thread_.request_stop();
        transcript_drain_thread_.request_stop();
        if (directory_worker_thread_.joinable())
        {
            directory_worker_thread_.join();
        }
        if (ingest_worker_thread_.joinable())
        {
            ingest_worker_thread_.join();
        }
        if (transcript_drain_thread_.joinable())
        {
            transcript_drain_thread_.join();
        }

        // worktree_reap_
        // thread_ and build_census_thread_ join here too now, explicitly,
        // belt-and-braces alongside build_census_state_'s own declaration
        // move (Server.hpp, ahead of both threads — see that comment for
        // the actual UAF this fixes). Unlike the three threads just above,
        // neither of these touches dispatch_mutex_ or db() (each opens its
        // own connection, or none at all — see their own Server.hpp
        // comments), so there's no ordering requirement relative to the
        // lock block right below; this only has to happen before this
        // function returns and build_census_state_'s own implicit member
        // destruction begins. Placed here, right after the other explicit
        // joins, purely so every "stop background threads before tearing
        // anything down" step reads as one group.
        worktree_reap_thread_.request_stop();
        build_census_thread_.request_stop();
        if (worktree_reap_thread_.joinable())
        {
            worktree_reap_thread_.join();
        }
        if (build_census_thread_.joinable())
        {
            build_census_thread_.join();
        }

        // build_profile_refresh_
        // thread_ joins here too, same group, for a THIRD reason (see this
        // destructor's own top comment, step 3b): unlike the two threads
        // just above, it doesn't hold a raw pointer into Server-owned
        // state, but it DOES call write_queue_->post() once its (possibly
        // still in-flight) scan finishes, and that must land before write_
        // queue_->stop_and_drain() runs, well below. request_stop() here
        // only affects the NEXT wait — a job already mid-scan (started
        // before this call) still runs to completion, bounded by
        // resolve_build_profile_bounded's own deadline, before this join
        // returns.
        build_profile_refresh_thread_.request_stop();
        if (build_profile_refresh_thread_.joinable())
        {
            build_profile_refresh_thread_.join();
        }

        // The remote vector outbox pump submits to
        // write_queue_ too, so it joins here for build_profile_refresh_thread_'s
        // reason. A send in flight is bounded by its HTTP timeouts.
        remote_vector_sync_thread_.request_stop();
        if (remote_vector_sync_thread_.joinable())
        {
            remote_vector_sync_thread_.join();
        }

        // Every still-running `build`/
        // `test` job's own background std::jthread (ToolsBuild.cpp's
        // run_build_job_in_background, spawned from either the direct-start
        // or BuildJobScheduler deferred-start site) is tracked in
        // BuildJobRegistry rather than detached — see that class's own
        // header comment. cancel_all() kills each job's live subprocess so
        // its wait() loop returns promptly instead of blocking shutdown for
        // however long that subprocess would otherwise keep running;
        // join_all_threads() then blocks until every one of those threads
        // has actually returned. MUST run here, BEFORE write_queue_->
        // stop_and_drain() below — same reasoning as build_profile_refresh_
        // thread_'s own placement just above: a job thread's own
        // write_queue->submit(...).get() call needs the writer thread still
        // running to be serviced, or it deadlocks against a writer that
        // will never service it again.
        Orchestrator::BuildJobRegistry::instance().cancel_all();
        Orchestrator::BuildJobRegistry::instance().join_all_threads();

        // The job runner stops here, BEFORE write_queue_ drains -- a job between two
        // batches records 'interrupted' through the queue on its way out (resume continues it). The workers that
        // finish TaskRegistry runs are joined above, so their summary rows are already posted; nothing posts a
        // job row after this.
        job_runner_.reset();
        task_registry_->set_lifecycle_listener({});

        {
            const std::lock_guard<std::mutex> lock(*dispatch_mutex_);
            const std::size_t live_count = agent_session_registry_->list_session_ids().size();
            if (live_count > 0)
            {
                // write_queue_
                // is constructed eagerly now (Server::Server(), above) —
                // always safe to use here, same defensive posture
                // agent_session_registry_ already gets in this destructor.
                // This still submits through the writer thread (it hasn't
                // been stopped yet — that happens just below, AFTER this
                // final drain has had its chance to enqueue and wait on its
                // own shutdown-drain jobs).
                Tools::drain_and_reap_sessions(write_queue(), *agent_session_registry_, "shutdown-drain", /*cursor=*/0, /*budget=*/live_count);
                write_lifecycle_log("shutdown final drain sessions=" + std::to_string(live_count));
            }
        }

        // Durable teardown order: stop and
        // join every SessionDelivery worker WHILE the writer still runs. The
        // registry member itself is only destroyed after this body returns
        // -- i.e. after stop_and_drain() below -- and a worker's exit path
        // (mark_delivery_uncertain's finish_delivery_attempt, the receipt
        // release/recovery) or an in-flight claim submits WriteQueue jobs
        // and `.get()`s them; once the writer is stopped those are never
        // serviced and ~Server would block forever on the worker's join.
        // After the final drain above (it does not need the workers gone)
        // and outside dispatch_mutex_ (a join waits on worker threads that
        // never take it, but there is no reason to hold it across them).
        agent_session_registry_->stop_deliveries();

        // The real
        // stop_and_drain() body — request_stop the writer thread, drain
        // every job still queued (there should be none left after the
        // final drain above already ran and waited on its own work, but
        // any post()'d job still in flight from elsewhere gets to finish
        // too: "a clean stop must still drain"), then join.
        // Only reachable here, AFTER every other DB-touching thread
        // (directory/ingest/transcript-drain workers) has already been
        // joined above — nothing can enqueue new work onto write_queue_
        // from this point on, so this is a genuine, final drain, not a
        // race against a concurrent producer.
        // The work-board readers close BEFORE the
        // writer drains and the database closes. run_http has already joined
        // every request thread, so no board read should be in flight; close()
        // still waits for one that is, then closes every reader connection.
        if (snapshot_reader_)
        {
            snapshot_reader_->close();
            if (test_seams_->shutdown_step_hook)
            {
                test_seams_->shutdown_step_hook("snapshot-reader-closed");
            }
        }
        write_queue_->stop_and_drain();
        // The explicit, logged close (Database::close_now()) —
        // AFTER stop_and_drain() has returned, so nothing can still be
        // touching this connection.
        db().close_now();
        if (test_seams_->shutdown_step_hook)
        {
            test_seams_->shutdown_step_hook("database-closed");
        }
    }
    Server::Server(Server&&) noexcept = default;
    Server& Server::operator=(Server&&) noexcept = default;

    std::expected<bool, Error> Server::has_active_principal()
    {
        return Storage::any_active_principal_exists(db());
    }

    ToolDeps Server::tool_deps()
    {
        // ONE snapshot per ToolDeps — `provider` (raw, what
        // every Tools/*.cpp consumer reads) and `provider_keepalive` (owns
        // it) come from the same snapshot, so a reload mid-call can't free
        // the provider this call is using.
        const auto embedding = embedding_holder_->snapshot();
        ToolDeps deps{
            .db = db(),
            .write_queue = write_queue(),
            .provider = embedding->provider.get(),
            .pool = nullptr,
            .tasks = *task_registry_,
            .spawn_background_job =
                [this, provider_keepalive = embedding->provider](Indexing::DirectoryIndexJob job) {
                // FIFO enqueue onto the ONE directory worker (see
                // DirectoryQueueState's comment in Server.hpp for why one
                // worker replaced the old
                // jthread-per-job free-for-all). Everything the job's
                // raw pointers reference is owned by this Server and
                // outlives the worker: directory_worker_thread_ is
                // joined (drained, not abandoned) before db()/
                // task_registry_ die, reverse declaration order.
                // EXCEPT the embedding provider, which a
                // reload can replace while the job waits or runs — the
                // job's `provider` came from this same snapshot
                // (ToolsIndex/ToolsMemory copy deps.provider), so the
                // snapshot's keep-alive travels with the job and the
                // worker holds it until run_directory_index returns.
                {
                    const std::lock_guard lock(directory_queue_->mutex);
                    directory_queue_->jobs.push_back(QueuedDirectoryJob{std::move(job), provider_keepalive});
                }
                directory_queue_->cv.notify_one();
            },
            .db_mutex = dispatch_mutex_.get(),
            // Forwards straight to ScopedMutexHoldTimer::
            // note_unlocked_ms — thread_local-routed to whichever timer is
            // currently active on the calling thread, not a Server-owned
            // accumulator (see that method's own comment, Server.hpp).
            .note_dispatch_unlocked_ms = [](std::chrono::milliseconds ms) { ScopedMutexHoldTimer::note_unlocked_ms(ms); },
            .own_agent_session_id = own_agent_session_id_,
            .agent_session_registry = agent_session_registry_.get(),
            // See ToolDeps::
            // daemon_url/daemon_token's own comment for the full reasoning.
            // own_agent_session_id_ set means this whole process IS a
            // nested per-session kaarne.exe — use whatever IT learned from
            // its own environment. Unset means this process IS the daemon
            // (or a direct-handler test with neither) — use ITS OWN address/
            // secret so a top-level launch handed straight to THIS process
            // still seeds its child's env_overrides correctly, recursing
            // from any depth. http_bind_/daemon_proxy_token_ empty (never
            // ran run_http, or not the dashboard process) collapses to
            // nullopt, same "nothing to hand down" as a genuinely nested
            // process with no daemon coordinates of its own.
            .daemon_url = own_agent_session_id_ ? nested_daemon_url_
                                                 : (http_bind_.empty() ? std::nullopt : std::optional<std::string>(http_bind_)),
            .daemon_token = own_agent_session_id_
                ? nested_daemon_token_
                : (daemon_proxy_token_.empty() ? std::nullopt : std::optional<std::string>(daemon_proxy_token_)),
            .database_path = database_path_,
            .arm_external_session_id_capture =
                [this](const std::string& session_id) { external_session_id_pending_capture_.insert(session_id); },
            // See ToolDeps::
            // refresh_daemon_coords's own comment (ToolDeps.hpp) for the
            // full contract. The daemon's own address/token (own_agent_
            // session_id_ unset) never goes stale this way — its own
            // http_bind_/daemon_proxy_token_ are recomputed by run_http/
            // create() themselves, not sourced from a sidecar — so this
            // only ever does real work for a nested per-session process.
            .refresh_daemon_coords =
                [this]() -> std::optional<std::pair<std::string, std::string>> {
                if (!own_agent_session_id_)
                {
                    return std::nullopt;
                }
                if (!refresh_nested_daemon_coords())
                {
                    // Nothing changed (or nothing new was found) -- the
                    // caller keeps its already-frozen daemon_url/
                    // daemon_token unchanged, per this field's own
                    // contract (ToolDeps.hpp).
                    return std::nullopt;
                }
                const std::lock_guard<std::mutex> lock(*nested_daemon_coords_mutex_);
                if (!nested_daemon_url_ || !nested_daemon_token_)
                {
                    return std::nullopt;
                }
                return std::make_pair(*nested_daemon_url_, *nested_daemon_token_);
            },
            // See ToolDeps::is_daemon_process /
            // daemon_identity_url. The daemon is the process that serves the
            // dashboard listener and is not itself a nested session.
            .is_daemon_process = !own_agent_session_id_ && !http_bind_.empty(),
            .snapshot_reader = snapshot_reader_.get(),
            .daemon_identity_url = [this]() -> std::optional<std::string> {
                if (!own_agent_session_id_ && !http_bind_.empty())
                {
                    return std::nullopt; // this process IS the daemon
                }
                if (own_agent_session_id_)
                {
                    const std::lock_guard<std::mutex> lock(*nested_daemon_coords_mutex_);
                    if (nested_daemon_url_)
                    {
                        return nested_daemon_url_;
                    }
                }
                else if (auto env_url = brand_env("DAEMON_URL"))
                {
                    return env_url;
                }
                // No coordinates in hand (a plain stdio process such as the
                // Chief's, or a nested one that never found any at startup):
                // the same sidecar channel nested startup uses. The token is
                // ignored — /api/version is public.
                const SidecarConfig sidecar_config = parse_daemon_sidecar_mode(brand_env("DAEMON_SIDECAR"));
                if (sidecar_config.mode == SidecarMode::Disabled)
                {
                    return std::nullopt;
                }
                const DaemonSidecar sidecar = sidecar_config.mode == SidecarMode::Override
                    ? read_daemon_sidecar_at(std::filesystem::path(sidecar_config.override_path))
                    : read_daemon_sidecar(brand_env("PROJECT_ROOT"));
                return sidecar.url;
            },
        };
#ifdef KAARNE_ENABLE_THREADING
        deps.pool = embedding_pool_.get();
#endif
#if KAARNE_ENABLE_DEBUG_TOOLS
        deps.debug_overrides = debug_overrides_.get();
#endif
        deps.provider_keepalive = embedding->provider;
        if (embedding->provider)
        {
            // Bounded query embed (timeout + breaker) for the snapshot's own
            // provider; a provider a direct-handler test swapped into
            // deps.provider by hand gets the plain call instead — the
            // holder can only keep alive what it published.
            deps.embed_query = [holder = embedding_holder_.get(), embedding](const Embedding::Provider& provider, std::string_view text) {
                if (&provider == embedding->provider.get())
                {
                    return holder->embed_query(embedding, text);
                }
                return embed_query_direct(provider, text);
            };
        }
        return deps;
    }

    std::shared_ptr<const EmbeddingProviderHolder::Snapshot> Server::reload_embedding_provider(std::string_view reason)
    {
        // Resolve + build first (a few DB rows, config validation — no
        // network), THEN swap under the holder's short lock. The replaced
        // snapshot is returned so it is released here, after that lock.
        auto next = build_embedding_snapshot(db(), local_secret_store_for_database(database_path_));
        const std::string summary = "embedding provider reloaded (" + std::string(reason) + "): source=" + next.source +
            (next.provider ? " model=" + next.model + " dimensions=" + std::to_string(next.dimensions)
                           : (next.config_error.empty() ? std::string(" (none)") : " rejected: " + next.config_error));
        auto previous = embedding_holder_->publish(std::move(next));
        write_lifecycle_log(summary);
        (void)previous;
        return embedding_holder_->snapshot();
    }

    // ------------------------------------------------------------------
    // EmbeddingProviderHolder (declaration + design comment:
    // Server.hpp).
    // ------------------------------------------------------------------
    struct EmbeddingProviderHolder::Worker
    {
        std::uint64_t generation = 0;
        std::thread thread;
        std::mutex mutex;
        std::condition_variable cv;
        bool done = false;      // guarded by `mutex`
        bool abandoned = false; // guarded by `mutex`: the caller stopped waiting (timeout)
        QueryEmbedResult result;
    };

    EmbeddingProviderHolder::EmbeddingProviderHolder() : EmbeddingProviderHolder(Options{}) {}

    EmbeddingProviderHolder::EmbeddingProviderHolder(Options options)
        : options_(options), current_(std::make_shared<const Snapshot>())
    {
    }

    EmbeddingProviderHolder::~EmbeddingProviderHolder()
    {
        std::vector<std::shared_ptr<Worker>> workers;
        {
            const std::lock_guard lock(mutex_);
            workers.swap(workers_);
        }
        // Outside mutex_: a finishing worker takes mutex_ to record its
        // outcome. Bounded by the provider's own HTTP timeouts.
        for (const auto& worker : workers)
        {
            if (worker->thread.joinable())
            {
                worker->thread.join();
            }
        }
    }

    std::shared_ptr<const EmbeddingProviderHolder::Snapshot> EmbeddingProviderHolder::snapshot() const
    {
        const std::lock_guard lock(mutex_);
        return current_;
    }

    std::shared_ptr<const EmbeddingProviderHolder::Snapshot> EmbeddingProviderHolder::publish(Snapshot next)
    {
        next.loaded_at = to_iso_utc_seconds(std::chrono::system_clock::now());
        std::shared_ptr<const Snapshot> previous;
        {
            const std::lock_guard lock(mutex_);
            next.generation = next_generation_++;
            previous = std::exchange(current_, std::make_shared<const Snapshot>(std::move(next)));
            failed_at_.reset();
            last_error_.reset();
            last_error_at_.reset();
        }
        return previous;
    }

    void EmbeddingProviderHolder::record_outcome_locked(std::uint64_t generation, const QueryEmbedResult& outcome)
    {
        if (generation != current_->generation)
        {
            return; // a replaced provider's late answer says nothing about the live one
        }
        if (outcome.vector)
        {
            failed_at_.reset();
            return;
        }
        failed_at_ = std::chrono::steady_clock::now();
        std::string reason = outcome.unavailable_reason;
        if (reason.starts_with(kSemanticUnavailablePrefix))
        {
            reason.erase(0, kSemanticUnavailablePrefix.size());
        }
        last_error_ = std::move(reason);
        last_error_at_ = to_iso_utc_seconds(std::chrono::system_clock::now());
    }

    void EmbeddingProviderHolder::on_worker_finished(const std::shared_ptr<Worker>& worker)
    {
        bool abandoned = false;
        {
            const std::lock_guard lock(worker->mutex);
            worker->done = true;
            abandoned = worker->abandoned;
        }
        worker->cv.notify_all();
        if (abandoned)
        {
            // Nobody is waiting any more: record the late outcome here (a
            // success closes the breaker the timeout opened).
            const std::lock_guard lock(mutex_);
            record_outcome_locked(worker->generation, worker->result);
        }
    }

    QueryEmbedResult EmbeddingProviderHolder::embed_query(const std::shared_ptr<const Snapshot>& snap, std::string_view text)
    {
        const auto unavailable = [](std::string reason) {
            QueryEmbedResult result;
            result.unavailable_reason = std::string(kSemanticUnavailablePrefix) + std::move(reason);
            return result;
        };
        if (!snap || !snap->provider)
        {
            return unavailable("no embedding provider is configured");
        }

        // Finished workers reaped below are joined when this goes out of
        // scope — on EVERY path, including the early "unavailable" returns,
        // and always after mutex_ is released (declared before the lock
        // guard, so destroyed after it). A joinable std::thread must never
        // reach its destructor (std::terminate).
        struct JoinOnExit
        {
            std::vector<std::shared_ptr<Worker>> workers;
            ~JoinOnExit()
            {
                for (const auto& w : workers)
                {
                    if (w->thread.joinable())
                    {
                        w->thread.join();
                    }
                }
            }
        } finished;
        std::shared_ptr<Worker> worker;
        {
            const std::lock_guard lock(mutex_);
            // Reap finished workers (joined below, outside the lock).
            std::erase_if(workers_, [&finished](const std::shared_ptr<Worker>& w) {
                const std::lock_guard worker_lock(w->mutex);
                if (w->done)
                {
                    finished.workers.push_back(w);
                    return true;
                }
                return false;
            });

            const bool live_generation = snap->generation == current_->generation;
            if (live_generation && failed_at_ && std::chrono::steady_clock::now() - *failed_at_ < options_.failure_cooldown)
            {
                return unavailable(
                    last_error_.value_or("the embedding provider failed") + " (not retried for " +
                    std::to_string(std::chrono::duration_cast<std::chrono::seconds>(options_.failure_cooldown).count()) +
                    " s after a failure)");
            }
            for (const auto& w : workers_)
            {
                const std::lock_guard worker_lock(w->mutex);
                if (w->abandoned && !w->done && w->generation == snap->generation)
                {
                    return unavailable("the previous query embedding has still not answered (timed out after " +
                        std::to_string(options_.query_timeout.count()) + " ms)");
                }
            }

            worker = std::make_shared<Worker>();
            worker->generation = snap->generation;
            try
            {
                // The worker owns its own snapshot copy (provider keep-alive)
                // and its own copy of the text; `this` outlives it (the
                // destructor joins every worker).
                worker->thread = std::thread([this, worker, snap, query = std::string(text)] {
                    worker->result = embed_query_direct(*snap->provider, query);
                    on_worker_finished(worker);
                });
            }
            catch (const std::system_error& error)
            {
                return unavailable(std::string("could not start the query embedding: ") + error.what());
            }
            workers_.push_back(worker);
        }

        std::unique_lock worker_lock(worker->mutex);
        if (worker->cv.wait_for(worker_lock, options_.query_timeout, [&worker] { return worker->done; }))
        {
            QueryEmbedResult result = worker->result;
            worker_lock.unlock();
            const std::lock_guard lock(mutex_);
            record_outcome_locked(worker->generation, result);
            return result;
        }
        worker->abandoned = true;
        worker_lock.unlock();
        auto result = unavailable("the embedding provider did not answer within " + std::to_string(options_.query_timeout.count()) + " ms");
        const std::lock_guard lock(mutex_);
        record_outcome_locked(worker->generation, result);
        return result;
    }

    EmbeddingProviderHolder::Health EmbeddingProviderHolder::health() const
    {
        const std::lock_guard lock(mutex_);
        Health health;
        health.last_error = last_error_;
        health.last_error_at = last_error_at_;
        health.last_attempt_failed = failed_at_.has_value();
        health.cooling_down = failed_at_ && std::chrono::steady_clock::now() - *failed_at_ < options_.failure_cooldown;
        for (const auto& w : workers_)
        {
            const std::lock_guard worker_lock(w->mutex);
            health.workers_in_flight += w->done ? 0 : 1;
        }
        return health;
    }

    bool Server::refresh_nested_daemon_coords()
    {
        if (!own_agent_session_id_)
        {
            // The daemon itself has no sidecar to refresh from -- its own
            // coordinates are its own http_bind_/daemon_proxy_token_,
            // recomputed directly by create()/run_http, never sourced from
            // a sidecar file at all.
            return false;
        }

        // Deliberately KAARNE_PROJECT_ROOT then KAARNE_REPO_ROOT, NOT
        // Server::create()'s own cwd-first bootstrap order (read_daemon_
        // sidecar's own comment, above in this file) -- see this method's
        // own header comment (Server.hpp) for why a long-lived process's
        // cwd is not trusted here the way it is at startup.
        kaarne::DaemonSidecarCoords fresh;
        if (const auto project_root = brand_env("PROJECT_ROOT"); project_root && !project_root->empty())
        {
            fresh = kaarne::read_daemon_sidecar(*project_root);
        }
        if (!fresh.daemon_url && !fresh.daemon_token)
        {
            if (const auto repo_root = brand_env("REPO_ROOT"); repo_root && !repo_root->empty())
            {
                fresh = kaarne::read_daemon_sidecar(*repo_root);
            }
        }
        if (!fresh.daemon_url || !fresh.daemon_token)
        {
            // Nothing usable found -- keep whatever is already cached
            // rather than clobbering a good pair with a partial read.
            return false;
        }

        const std::lock_guard<std::mutex> lock(*nested_daemon_coords_mutex_);
        const bool changed = nested_daemon_url_ != fresh.daemon_url || nested_daemon_token_ != fresh.daemon_token;
        if (changed)
        {
            nested_daemon_url_ = fresh.daemon_url;
            nested_daemon_token_ = fresh.daemon_token;
        }
        // Never the token -- mirrors
        // the startup "daemon-coords source=..." line's own discipline.
        write_lifecycle_log(std::string("daemon-coords refreshed source=sidecar changed=") + (changed ? "yes" : "no"));
        return changed;
    }

    // Same fopen/fallback shape as main.cpp's write_crash_line
    // — deliberately not shared code with it:
    // that one runs from a terminate/SIGABRT handler on a wounded process
    // and has its own reasons to stay minimal, this one runs on the
    // ordinary start/stop path. Silently gives up if neither .kaarne/ nor
    // the cwd itself is writable; a lifecycle log that can't be opened is
    // not worth crashing over.
    void Server::write_lifecycle_log(std::string_view line)
    {
        // Routed through the shared root
        // resolver (kaarne/LogPath.hpp) instead of a bare cwd-relative
        // fopen(".kaarne/server.log"), same as every other write_*_log
        // helper in this codebase now uses.
        kaarne::append_server_log_line(line);
    }

    // See
    // this method's own Server.hpp declaration comment for the full
    // design/lock-discipline reasoning. Two write_queue jobs (never a
    // direct db()/dispatch_mutex_ touch): the FIRST reads every repo this
    // machine has a local checkout for, plus a session snapshot; the
    // SECOND, only when a drift is both detected AND attributed to a
    // plausible session, raises the AgentNotificationStore row. Every
    // `git` subprocess this spawns (Orchestrator::check_git_config_drift)
    // runs on THIS thread, between the two jobs, with no lock of any kind
    // held.
    void Server::run_git_config_watch_pass(Storage::WriteQueue& write_queue)
    {
        struct ScanResult
        {
            std::vector<std::filesystem::path> repo_roots;
            std::vector<Orchestrator::ReapSessionRecord> records;
            std::unordered_map<std::string, std::int64_t> workspace_id_by_session;
        };

        // This pass's own record for GET
        // /api/status (`backgroundGit.configWatch`), written on every exit.
        BackgroundGitPassRecord pass;
        const auto pass_started = std::chrono::steady_clock::now();
        const std::uint64_t spawns_before = Orchestrator::git_spawns_on_this_thread();
        struct RecordOnExit
        {
            BackgroundGitPassRecord& pass;
            std::chrono::steady_clock::time_point started;
            std::uint64_t spawns_before;
            ~RecordOnExit()
            {
                pass.last_run_at = to_iso_utc_seconds(std::chrono::system_clock::now());
                pass.last_duration_ms =
                    std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started).count();
                pass.last_spawns = Orchestrator::git_spawns_on_this_thread() - spawns_before;
                const std::lock_guard lock(background_git_status_mutex());
                auto& record = config_watch_record();
                const std::uint64_t runs = record.runs + 1;
                const std::uint64_t total = record.total_spawns + pass.last_spawns;
                record = pass;
                record.runs = runs;
                record.total_spawns = total;
            }
        } record_on_exit{pass, pass_started, spawns_before};

        // Same "every repo this machine has a local checkout for, across
        // every workspace plus the unassigned bucket" derivation as
        // run_periodic_worktree_reap's own inline scan just below (see its
        // own comment on repo_local_root) — kept as its own small
        // copy here rather than factored into a shared helper: this one
        // also needs a session_id -> workspace_id map for the eventual
        // notification, which the reap tick has no use for, and the whole
        // scan is a handful of cheap indexed SELECTs, not logic worth the
        // extra indirection of a shared abstraction for two call sites.
        auto scan_result =
            write_queue
                .submit([](Storage::Database& db) -> std::expected<ScanResult, Error> {
                    ScanResult scan;
                    std::vector<std::optional<std::int64_t>> workspace_scopes{std::nullopt}; // the unassigned bucket
                    if (auto workspaces = Storage::list_workspaces(db); workspaces)
                    {
                        for (const auto& workspace : *workspaces)
                        {
                            workspace_scopes.push_back(workspace.workspace_id);
                        }
                    }
                    for (const auto& scope : workspace_scopes)
                    {
                        auto repos = Storage::list_repos(db, scope);
                        if (!repos)
                        {
                            continue;
                        }
                        for (const auto& repo : *repos)
                        {
                            auto local_root = Storage::repo_local_root(db, repo.repo_id);
                            if (local_root && local_root->has_value() && !(*local_root)->empty())
                            {
                                scan.repo_roots.push_back(path_from_utf8(**local_root));
                            }
                        }
                    }

                    auto session_rows = Storage::list_agent_sessions_for_workspaces(
                        db, std::nullopt, Storage::AgentSessionFilter{.include_quick = true});
                    if (session_rows)
                    {
                        scan.records.reserve(session_rows->size());
                        for (auto& row : *session_rows)
                        {
                            scan.workspace_id_by_session[row.session_id] = row.workspace_id;
                            scan.records.push_back(Orchestrator::ReapSessionRecord{
                                .session_id = row.session_id, .status = row.status, .working_dir = row.working_dir});
                        }
                    }
                    return scan;
                })
                .get();

        if (!scan_result)
        {
            write_lifecycle_log("git-config-watch tick skipped: " + scan_result.error().message);
            pass.last_result = "scan failed: " + scan_result.error().message;
            return;
        }

        // One read per REPOSITORY, not per
        // registration -- nested registrations (C:/Projects/app and its
        // src/kaarne/* subdirectories, 16 rows over one .git on the live box)
        // share one shared config file, so they share one check, made on the
        // primary checkout's own registration (Orchestrator::
        // unique_repo_roots_by_common_dir). The order rotates (cursor) so the
        // spawn budget below never starves the same repos.
        const std::vector<std::filesystem::path> unique_roots = Orchestrator::unique_repo_roots_by_common_dir(scan_result->repo_roots);
        pass.last_repos = scan_result->repo_roots.size();
        pass.last_roots = unique_roots.size();
        pass.last_result = "ok";
        std::size_t start = 0;
        {
            const std::lock_guard lock(config_watch_cursor_mutex());
            start = unique_roots.empty() ? 0 : config_watch_cursor() % unique_roots.size();
        }
        std::optional<std::size_t> first_deferred;
        std::size_t spawned = 0;

        // Every git this pass spawns is
        // labelled, so the census/server.log name it.
        const Orchestrator::ScopedGitLogLabel git_label("config-watch");
        for (std::size_t position = 0; position < unique_roots.size(); ++position)
        {
            const std::size_t index = (start + position) % unique_roots.size();
            const std::filesystem::path& repo_root = unique_roots[index];
            if (spawned >= kGitConfigWatchSpawnBudgetPerPass)
            {
                if (!first_deferred)
                {
                    first_deferred = index;
                }
                ++pass.last_deferred;
                continue;
            }
            Orchestrator::GitConfigDriftCheck check;
            auto changed_keys = Orchestrator::check_git_config_drift(repo_root, &check);
            spawned += check.spawned ? 1 : 0;
            pass.last_unchanged += check.unchanged ? 1 : 0;
            if (changed_keys.empty())
            {
                continue;
            }

            std::string keys_joined;
            for (const auto& key : changed_keys)
            {
                if (!keys_joined.empty())
                {
                    keys_joined += ", ";
                }
                keys_joined += key;
            }
            write_lifecycle_log(
                "git-config-drift repo=" + utf8_string(repo_root) + " keys=[" + keys_joined
                + "] -- shared .git/config changed outside a provision_worktree baseline");

            // Best-effort attribution (a
            // plausible-nearest-session guess, not a guarantee) — the
            // shared config FILE's own mtime against every currently
            // RUNNING worktree of this repo's own directory mtime. A
            // missing/unreadable config file, or no candidate within the
            // window, means no attribution -- the drift is still logged
            // above either way, this only gates the notification below.
            std::error_code mtime_ec;
            const auto config_mtime = std::filesystem::last_write_time(repo_root / ".git" / "config", mtime_ec);
            std::optional<std::string> attributed_session_id;
            if (!mtime_ec)
            {
                const auto running = Orchestrator::list_running_worktrees_for_repo(repo_root, scan_result->records);
                attributed_session_id = Orchestrator::best_effort_attribute_git_config_write(running, config_mtime);
            }
            if (!attributed_session_id)
            {
                write_lifecycle_log(
                    "git-config-drift repo=" + utf8_string(repo_root) + ": no plausible session to attribute -- notification skipped");
                continue;
            }

            auto workspace_it = scan_result->workspace_id_by_session.find(*attributed_session_id);
            if (workspace_it == scan_result->workspace_id_by_session.end())
            {
                write_lifecycle_log(
                    "git-config-drift repo=" + utf8_string(repo_root) + " attributed session=" + *attributed_session_id
                    + " has no known workspace -- notification skipped");
                continue;
            }

            const std::string message = "Shared git config changed outside Kaarne's own worktree provisioning: ["
                + keys_joined + "] in " + utf8_string(repo_root)
                + "/.git/config -- best-effort attribution to this session, may not be the actual writer.";
            // kind="git_config_drift" (default is "user", every ordinary
            // session(action="notify") call) is the column AgentSessionJson
            // .cpp's batch_git_config_drift_notifications reads back to
            // raise the board-row badge, alongside
            // the rail notification this row was already carrying.
            auto notified =
                write_queue
                    .submit([workspace_id = workspace_it->second, session_id = *attributed_session_id,
                                message](Storage::Database& db) {
                        return Storage::create_notification(
                            db, workspace_id, session_id, message, Storage::AgentNotificationProvenance{.author_id = std::nullopt},
                            "git_config_drift");
                    })
                    .get();
            if (!notified)
            {
                write_lifecycle_log(
                    "git-config-drift repo=" + utf8_string(repo_root) + ": notification write failed: " + notified.error().message);
            }
        }
        {
            const std::lock_guard lock(config_watch_cursor_mutex());
            config_watch_cursor() = first_deferred.value_or(start);
        }
    }

    // See this method's own declaration comment
    // (Server.hpp) for the full design. `dispatch_mutex`/`write_queue`/
    // `registry` are raw pointers into Server-owned state, valid for the
    // rest of the process's life once ensure_transcript_drain_started()
    // below has decided it's safe to hand them out (i.e. `this` has
    // settled at its final address) — this static function itself never
    // touches `this`.
    void Server::run_transcript_drain(
        std::stop_token stop_token, std::mutex* dispatch_mutex, Storage::WriteQueue* write_queue,
        Orchestrator::AgentSessionRegistry* registry, std::chrono::milliseconds interval,
        std::unordered_set<std::string>* pending_capture, Server* self)
    {
        // Same stop_token-interruptible-sleep idiom as
        // Storage::run_periodic_backup (PeriodicBackup.cpp) — nothing
        // ever notifies this condition_variable_any, it exists purely so
        // a shutdown request wakes this thread immediately instead of
        // waiting out the rest of `interval`. Sleeping FIRST (not
        // draining immediately on start) means a short-lived test Server
        // — destroyed well within one interval — never actually runs a
        // drain pass at all.
        std::mutex wait_mutex;
        std::condition_variable_any wait_cv;

        // carries across ticks (not reset to 0 each time)
        // so a budget-capped pass still eventually visits every session id
        // in the registry, not just the same front slice forever; see
        // Tools::drain_and_reap_sessions's own header comment for the full
        // windowing contract this cursor feeds.
        std::size_t cursor = 0;

        // counts ticks of THIS loop so run_git_config_watch_pass below can
        // fire on a coarser cadence (kGitConfigWatchTickStride) than the
        // 2s-ish `interval` itself — see that constant's own comment for
        // why. Fires on tick 0 (the `== 0` arm below) as well as every
        // later multiple, so a freshly started daemon runs its first pass
        // immediately rather than waiting out a full stride.
        std::size_t git_config_watch_tick = 0;

        // The rotation driver's state (in-
        // flight handoffs/compactions, cooldowns) lives for this thread's
        // lifetime and is touched by this thread alone. A daemon restart
        // forgets it: an interrupted rotation is simply re-evaluated from
        // scratch at the next safe point (worst case, a second handoff
        // instruction), never half-applied.
        Tools::ContextRotationState context_rotation_state;
        Tools::WakeSchedulerState wake_scheduler_state;
        Tools::ApiResumeState api_resume_state;
        std::size_t context_rotation_tick = 0;
        std::size_t stale_running_tick = 0;

        // progress-tripwire slot, see
        // Storage::ProgressTripwire. Its limit is max(3 x interval, the
        // hang-watchdog threshold) — a drain tick waits on dispatch_mutex_
        // below, so a stall here is often the first visible symptom of a
        // wedged holder (which category (1) names separately).
        Storage::ScopedProgressSlot progress_slot(
            "transcript-drain", std::chrono::duration_cast<std::chrono::milliseconds>(interval));

        // Test seam (Server.hpp's TEST SEAMS block): read once — set only
        // before this thread starts. Production never enables it.
        TestSeams& seams = *self->test_seams_;
        const bool manual_ticks = [&] {
            const std::lock_guard seams_lock(seams.mutex);
            return seams.manual_drain_ticks;
        }();
        std::uint64_t serving_tick = 0;
        // Ticks in a row that ended in an exception (see the catch at the end of the tick).
        std::uint64_t consecutive_tick_failures = 0;

        while (true)
        {
            if (!manual_ticks)
            {
                std::unique_lock lock(wait_mutex);
                wait_cv.wait_for(lock, stop_token, interval, [] { return false; });
            }
            else
            {
                // Manual mode: still wake every `interval` and tick the
                // progress slot (an idle test thread is not a stalled one),
                // but only fall through to a pass once a test asked for it.
                std::unique_lock seams_lock(seams.mutex);
                while (!stop_token.stop_requested())
                {
                    if (seams.cv.wait_for(seams_lock, stop_token, interval, [&] {
                            return seams.drain_ticks_requested > seams.drain_ticks_completed;
                        }))
                    {
                        break;
                    }
                    progress_slot.tick();
                }
                serving_tick = seams.drain_ticks_requested;
            }

            if (stop_token.stop_requested())
            {
                return;
            }
            progress_slot.tick();
            FreezeSignals::transcript_drain_tick();
            TranscriptDrainTickReport tick_report;

            // The WHOLE tick runs inside this try. A
            // std::bad_alloc (machine out of commit) thrown in try_cleanup_worktree's session list found no handler
            // on this thread; MSVC then calls std::terminate WITHOUT unwinding the stack, so `db_lock` below was
            // never destroyed and dispatch_mutex_ stayed held while abort() waited on a Debug CRT dialog. With a
            // handler here the unwind runs every destructor first (UnlockForSlowIo relocks, then db_lock releases),
            // and only then the catch body. Decision: SKIP the tick, never exit -- the allocation failure came from
            // the machine, not from this thread's state, and the next tick re-reads everything it needs.
            // The catch bodies allocate nothing themselves (fixed buffer); the log line is best-effort.
            char tick_failure[256] = {};
            try
            {
                // Deliberately BEFORE db_lock/ScopedMutexHoldTimer below:
                // run_git_config_watch_pass spawns real `git` subprocesses
                // (Orchestrator::check_git_config_drift), which must never run
                // while dispatch_mutex_ is held (this thread's own slow-I/O-
                // never-under-dispatch_mutex_ discipline, same reasoning
                // the comment just below gives for drain_and_
                // reap_sessions' two `.get()` waits). Its own DB access goes
                // through `write_queue`, never dispatch_mutex_/db() directly —
                // see that function's own Server.hpp declaration comment.
                // The step itself lives in
                // run_background_git_step (public, so the spawn-storm fixture
                // drives this exact code).
                run_background_git_step(*write_queue, git_config_watch_tick, !self->own_agent_session_id_ && !self->http_bind_.empty());
                ++git_config_watch_tick;

                // Same per-tick ScopedMutexHoldTimer discipline as the SSE
                // route's own drain block (ApiRoutes.cpp) — db()'s one
                // connection may never be touched by two threads at once, so
                // this thread takes the SAME dispatch_mutex_ every other
                // DB-touching path does, and a slow pass here is exactly as
                // suspect as a slow tool call would be. Bounded to at most
                // kTranscriptDrainBudgetPerTick sessions (see that constant's
                // own comment) — this hold is now provably short regardless of
                // how large the registry's backlog has grown, not just
                // "usually fine".
                // drain_and_reap_sessions NOW does
                // slow I/O of its own — the two `.get()` waits it releases
                // dispatch_mutex_ around below (Mcp::UnlockForSlowIo) — so the
                // "nothing to exclude" reasoning this comment used to state no
                // longer holds. The excluded
                // time this releases now lands in THIS `db_lock` timer's own
                // per-instance accumulator via the thread_local
                // ScopedMutexHoldTimer::note_unlocked_ms routing (Server.hpp,
                // ScopedMutexHoldTimer's own comment) — safe because
                // drain_and_reap_sessions below runs synchronously, on this
                // SAME thread, strictly inside this timer's own lifetime, never
                // concurrently with any OTHER thread's own timer (which now has
                // its own, separate accumulator and can't be clobbered by this
                // one). `self` (not `this` — this is a static function) is
                // available and safe to dereference here for the exact reason
                // every other `self->` use below already is: this thread only
                // starts once Server has settled at its final address
                // (ensure_transcript_drain_started's own comment).
                const ScopedMutexHoldTimer db_lock(*dispatch_mutex, "background transcript drain", self->dispatch_holder_.get());
                // `exited_ids` collects every
                // session this tick's own pass just confirmed Exited and
                // erased, so the natural-exit worktree reap below runs only
                // for sessions THIS call actually reaped, never a stale list
                // from a previous tick (a fresh local each time, not a
                // Server-owned accumulator).
                std::vector<std::string> exited_ids;
                // Pass this thread's own dispatch_mutex + a note callback (same
                // ScopedMutexHoldTimer::note_unlocked_ms forwarding as
                // Server::unlock_dispatch_for_slow_io()'s own lambda,
                // Server.hpp) through, so drain_and_reap_sessions's own two
                // internal `.get()` waits release THIS mutex around their own
                // wait instead of holding it for the writer's full retry
                // budget — the actual fix for the
                // "background transcript drain" 16-18s dispatch_mutex long-hold
                // mechanism.
                cursor = Tools::drain_and_reap_sessions(
                    *write_queue, *registry, "background-drain", cursor, kTranscriptDrainBudgetPerTick, &exited_ids, dispatch_mutex,
                    [](std::chrono::milliseconds ms) { ScopedMutexHoldTimer::note_unlocked_ms(ms); });
                // runs AFTER the generic sweep above,
                // not before — this version reads only what's ALREADY
                // persisted (see this function's own declaration comment,
                // Server.hpp, and capture_pending_external_ids_from_persisted_
                // rows's own definition comment, this file, for why it no
                // longer touches the live pipe at all), so ordering it after
                // the sweep means anything THAT sweep just persisted this
                // very tick is already visible here too, not just whatever
                // landed on some earlier tick.
                capture_pending_external_ids_from_persisted_rows(write_queue->database(), *write_queue, *pending_capture);

                // Test seam: manual-tick mode only, still under `db_lock` -- the point where the
                // allocation failure described above was thrown (try_cleanup_worktree, just below). Production never sets it.
                if (manual_ticks)
                {
                    std::function<void()> fault;
                    {
                        const std::lock_guard seams_lock(seams.mutex);
                        fault = seams.drain_tick_fault_hook;
                    }
                    if (fault)
                    {
                        fault();
                    }
                }

                // The natural-exit hook: the
                // SAME single-worktree reap the /stop, /kill, /delete, and
                // cascade routes already run after they act on a session
                // (Server::try_cleanup_worktree, ApiRoutes.cpp), now also run
                // for a session that exited on its own with nobody calling
                // any of those routes at all — before this hook
                // existed, a
                // session's build/ (and, if unchanged, its whole checkout)
                // just sat there forever once the process quit by itself.
                // force=false, same as every route's own default: the
                // policy (delete build/ always; the checkout only if
                // unchanged) applies here exactly like anywhere else — a
                // session that exited with real uncommitted work in its
                // worktree still keeps that checkout, only build/ is
                // reclaimed. A
                // RESUMABLE exit (external session id captured) keeps even a
                // clean checkout -- only build/ goes; the 24 h stale reap and
                // an explicit delete remove the tree later. Still inside `db_lock`'s own hold (not released
                // first): try_cleanup_worktree's own unlock_dispatch_for_
                // slow_io() call is what actually releases dispatch_mutex_
                // for the git/filesystem work per session, the same
                // pattern every route-driven caller already uses — this loop
                // is not doing anything a route body wouldn't.
                for (const auto& exited_session_id : exited_ids)
                {
                    // A resume, or interrupt-then-
                    // auto-respawn (ApiRoutes.cpp's own RespawnInFlightMark,
                    // reused), can have killed this exact
                    // session's process — making the pass above see it as
                    // genuinely Exited and add it to exited_ids — while still
                    // mid-restart() for the SAME session_id, with
                    // dispatch_mutex_ released for most of that window (same
                    // window the SSE gap-check already gates on, Server.hpp's
                    // own respawn_in_flight_session_ids_ comment). Cleaning up
                    // the worktree here would race that in-flight restart():
                    // the new process gets spawned into a directory this same
                    // tick is concurrently deleting. Checked under
                    // dispatch_mutex_ (this loop's own db_lock, above) — the
                    // same lock the mark itself is guarded by — so this read
                    // is never torn against a concurrent RespawnInFlightMark
                    // constructor/destructor.
                    if (self->respawn_in_flight_session_ids_.contains(exited_session_id))
                    {
                        if (manual_ticks)
                        {
                            tick_report.skipped_respawn_in_flight.push_back(exited_session_id);
                        }
                        continue;
                    }
                    (void)self->try_cleanup_worktree(exited_session_id, /*force=*/false, "natural_exit");
                }

                // Still inside `db_lock` (the
                // pass reads deps.db under it and releases it around every
                // write/registry wait via UnlockForSlowIo, exactly like a tool
                // call; deps.dispatch_mutex_held_by_caller says so). Runs
                // AFTER the drain/reap above, so it reads this tick's freshly
                // persisted usage and never acts on a session this tick just
                // reaped. Only the daemon (the process owning every live
                // agent process) drives rotation. Never lets an exception
                // escape this thread.
                if (manual_ticks || context_rotation_tick % kContextRotationTickStride == 0)
                {
                    try
                    {
                        auto deps = self->tool_deps();
                        if (deps.is_daemon_process)
                        {
                            deps.dispatch_mutex_held_by_caller = dispatch_mutex;
                            deps.dispatch_holder_for_caller = self->dispatch_holder_.get();
                            // Ahead of the rotation pass, see run_wake_pass.
                            auto wake = self->run_wake_pass_on_tick(deps, wake_scheduler_state);
                            if (manual_ticks)
                            {
                                tick_report.wake = std::move(wake);
                            }
                            // After the wake pass (a lead it just woke has a new
                            // turn on its transcript), before the rotation pass (a session rotated there is cancelled
                            // on the next tick). Same deps, same lock discipline.
                            auto api_resume = self->run_api_resume_pass_on_tick(deps, api_resume_state);
                            if (manual_ticks)
                            {
                                tick_report.api_resume = std::move(api_resume);
                            }
                            // The flow engine -- dark unless
                            // the instance setting flow_engine_enabled is on (FlowEngine.hpp).
                            (void)Flow::run_flow_engine_tick(deps);
                            auto rotation = Tools::run_context_rotation_pass(deps, context_rotation_state);
                            for (const auto& [predecessor, successor] : rotation.rotated)
                            {
                                write_lifecycle_log("context-rotated session=" + predecessor + " successor=" + successor);
                            }
                            if (manual_ticks)
                            {
                                tick_report.context_rotation = std::move(rotation);
                            }
                        }
                    }
                    catch (const std::exception& error)
                    {
                        write_lifecycle_log(std::string("context-rotation pass threw: ") + error.what());
                    }
                }
                ++context_rotation_tick;

                // close the rows still 'running' whose
                // recorded process (pid + start token) is proven gone. Daemon only (it owns the process table view of
                // this machine's rows), still inside `db_lock` like the pass above: the scan reads deps.db under it,
                // and the OS probes plus the one bounded writer job run with it released (UnlockForSlowIo).
                if (manual_ticks || stale_running_tick % kStaleRunningRowsTickStride == 0)
                {
                    try
                    {
                        auto deps = self->tool_deps();
                        if (deps.is_daemon_process)
                        {
                            deps.dispatch_mutex_held_by_caller = dispatch_mutex;
                            deps.dispatch_holder_for_caller = self->dispatch_holder_.get();
                            auto stale = close_proven_dead_running_sessions(deps);
                            if (!stale)
                            {
                                write_lifecycle_log("stale-running-rows pass failed: " + stale.error().message);
                            }
                            else
                            {
                                for (const auto& closed : stale->closed)
                                {
                                    write_lifecycle_log("stale-running-rows session=" + closed + " closed: process (pid + start token) gone");
                                }
                                if (!stale->no_identity.empty() || stale->deferred != 0 || !stale->changed.empty())
                                {
                                    std::string line = "stale-running-rows left: noIdentity=" + std::to_string(stale->no_identity.size()) +
                                        " deferred=" + std::to_string(stale->deferred) + " moved=" + std::to_string(stale->changed.size());
                                    for (const auto& id : stale->no_identity)
                                    {
                                        line += " " + id;
                                    }
                                    write_lifecycle_log(line);
                                }
                                if (manual_ticks)
                                {
                                    tick_report.stale_running_ran = true;
                                    tick_report.stale_running_closed = std::move(stale->closed);
                                    tick_report.stale_running_no_identity = std::move(stale->no_identity);
                                }
                            }
                        }
                    }
                    catch (const std::exception& error)
                    {
                        write_lifecycle_log(std::string("stale-running-rows pass threw: ") + error.what());
                    }
                }
                ++stale_running_tick;

                if (manual_ticks)
                {
                    tick_report.exited_ids = std::move(exited_ids);
                }
            }
            catch (const std::bad_alloc&)
            {
                std::snprintf(tick_failure, sizeof(tick_failure), "%s", "std::bad_alloc");
            }
            catch (const std::exception& error)
            {
                std::snprintf(tick_failure, sizeof(tick_failure), "%s", error.what());
            }
            catch (...)
            {
                std::snprintf(tick_failure, sizeof(tick_failure), "%s", "non-std exception");
            }
            // Here `db_lock` is gone on every path: dispatch_mutex_ is free whether the tick finished or threw.
            if (tick_failure[0] != 0)
            {
                ++consecutive_tick_failures;
                try
                {
                    write_lifecycle_log(std::string("transcript-drain tick failed: ") + tick_failure
                        + " -- dispatch_mutex released, tick skipped, consecutive=" + std::to_string(consecutive_tick_failures));
                    if (manual_ticks)
                    {
                        tick_report.failure = tick_failure;
                    }
                }
                catch (...)
                {
                    // Still out of memory: no line. The next tick tries again.
                }
            }
            else
            {
                consecutive_tick_failures = 0;
            }

            if (manual_ticks)
            {
                {
                    const std::lock_guard seams_lock(seams.mutex);
                    seams.last_drain_tick = std::move(tick_report);
                    seams.drain_ticks_completed = serving_tick;
                }
                seams.cv.notify_all();
            }
        }
    }

    void Server::run_background_git_step(Storage::WriteQueue& write_queue, std::size_t tick, bool is_daemon_process)
    {
        // Every stdio and per-session sidecar runs this same
        // drain loop (Server::run() starts it too), so if each one re-read the
        // git config of EVERY registered repo every 30 s the git calls would
        // multiply by sessions x registrations. One process watching is enough: the
        // repo set and the sessions it attributes to are machine-wide (the
        // DB), and drift is now noted once, not once per process. Only the
        // dashboard daemon runs the pass -- the same gate context-rotation
        // uses a few lines further down the same tick.
        if (!is_daemon_process)
        {
            return;
        }
        if (tick % kGitConfigWatchTickStride == 0)
        {
            run_git_config_watch_pass(write_queue);
        }
    }

    nlohmann::json Server::background_git_status_json()
    {
        BackgroundGitPassRecord config_watch;
        BackgroundGitPassRecord reap;
        {
            const std::lock_guard lock(background_git_status_mutex());
            config_watch = config_watch_record();
            reap = worktree_reap_record();
        }
        const auto pass_json = [](const BackgroundGitPassRecord& record) {
            return nlohmann::json{
                {"lastRunAt", record.last_run_at.empty() ? nlohmann::json(nullptr) : nlohmann::json(record.last_run_at)},
                {"lastDurationMs", record.last_run_at.empty() ? nlohmann::json(nullptr) : nlohmann::json(record.last_duration_ms)},
                {"lastSpawns", record.last_run_at.empty() ? nlohmann::json(nullptr) : nlohmann::json(record.last_spawns)},
                {"lastRepos", record.last_repos},
                {"lastRoots", record.last_roots},
                {"lastResult", record.last_result.empty() ? nlohmann::json(nullptr) : nlohmann::json(record.last_result)},
                {"runs", record.runs},
                {"totalSpawns", record.total_spawns},
            };
        };
        nlohmann::json config_watch_json = pass_json(config_watch);
        config_watch_json["lastUnchanged"] = config_watch.last_unchanged;
        config_watch_json["lastDeferred"] = config_watch.last_deferred;
        config_watch_json["cadenceSeconds"] =
            std::chrono::duration_cast<std::chrono::seconds>(kTranscriptDrainInterval * kGitConfigWatchTickStride).count();
        config_watch_json["spawnBudgetPerPass"] = kGitConfigWatchSpawnBudgetPerPass;
        config_watch_json["runsIn"] = "daemon";
        nlohmann::json reap_json = pass_json(reap);
        const std::int64_t reap_interval = worktree_reap_interval_seconds_seen().load();
        reap_json["cadenceSeconds"] = reap_interval < 0 ? nlohmann::json(nullptr) : nlohmann::json(reap_interval);
        reap_json["runsIn"] = "daemon";
        nlohmann::json by_label = nlohmann::json::object();
        std::uint64_t total = 0;
        for (const auto& [label, count] : Orchestrator::git_spawn_counts())
        {
            by_label[label] = count;
            total += count;
        }
        return nlohmann::json{
            {"configWatch", std::move(config_watch_json)},
            {"worktreeReap", std::move(reap_json)},
            {"gitSpawnsTotal", total},
            {"gitSpawnsByLabel", std::move(by_label)},
        };
    }

    void Server::set_transcript_drain_manual_ticks_for_test()
    {
        const std::lock_guard seams_lock(test_seams_->mutex);
        test_seams_->manual_drain_ticks = true;
    }

    std::optional<Server::TranscriptDrainTickReport> Server::run_transcript_drain_tick_for_test(std::chrono::milliseconds timeout)
    {
        TestSeams& seams = *test_seams_;
        std::unique_lock seams_lock(seams.mutex);
        if (!seams.manual_drain_ticks)
        {
            return std::nullopt;
        }
        const std::uint64_t wanted = ++seams.drain_ticks_requested;
        seams.cv.notify_all();
        if (!seams.cv.wait_for(seams_lock, timeout, [&] { return seams.drain_ticks_completed >= wanted; }))
        {
            return std::nullopt;
        }
        return seams.last_drain_tick;
    }

    void Server::set_transcript_drain_fault_hook_for_test(std::function<void()> hook)
    {
        const std::lock_guard seams_lock(test_seams_->mutex);
        test_seams_->drain_tick_fault_hook = std::move(hook);
    }

    void Server::set_background_fault_hook_for_test(std::function<void(std::string_view)> hook)
    {
        {
            // The directory worker is static and reads its hook off its own queue state.
            const std::lock_guard queue_lock(directory_queue_->mutex);
            directory_queue_->fault_hook = hook;
        }
        const std::lock_guard seams_lock(test_seams_->mutex);
        test_seams_->background_fault_hook = std::move(hook);
    }

    std::uint64_t Server::sibling_check_rows_read_for_test() const
    {
        return test_seams_->sibling_check_rows_read.load();
    }

    void Server::set_resume_kill_window_hook_for_test(RespawnWindowTestHook hook)
    {
        test_seams_->resume_kill_window_hook = std::move(hook);
    }

    void Server::set_interrupt_respawn_restart_window_hook_for_test(RespawnWindowTestHook hook)
    {
        test_seams_->interrupt_respawn_restart_window_hook = std::move(hook);
    }

    void Server::set_sse_close_decision_hook_for_test(RespawnWindowTestHook hook)
    {
        test_seams_->sse_close_decision_hook = std::move(hook);
    }

    void Server::set_sse_after_counters_sync_hook_for_test(RespawnWindowTestHook hook)
    {
        test_seams_->sse_after_counters_sync_hook = std::move(hook);
    }

    void Server::set_work_board_read_hook_for_test(std::function<void()> hook)
    {
        test_seams_->work_board_read_hook = std::move(hook);
    }

    void Server::set_work_board_etag_clock_for_test(std::function<std::int64_t()> clock)
    {
        test_seams_->work_board_etag_clock = std::move(clock);
    }

    void Server::set_shutdown_step_hook_for_test(std::function<void(std::string_view)> hook)
    {
        test_seams_->shutdown_step_hook = std::move(hook);
    }

    std::uint64_t Server::sse_ticks_without_live_process_for_test() const
    {
        return test_seams_->sse_ticks_without_live_process.load();
    }

    Storage::BackupScheduler* Server::backup_scheduler_for_test() const
    {
        return backup_scheduler_.get();
    }

    std::shared_ptr<const Orchestrator::ReclaimListing> Server::run_reclaim_listing_tick_for_test(
        Storage::Database& db, Orchestrator::PersistedBuildCensus census)
    {
        {
            const std::lock_guard<std::mutex> lock(build_census_state_->mutex);
            build_census_state_->census = std::move(census);
        }
        run_reclaim_listing_tick(db, build_census_state_.get(), [] { return false; });
        const std::lock_guard<std::mutex> lock(build_census_state_->mutex);
        return build_census_state_->census ? build_census_state_->census->reclaim : nullptr;
    }

    Server::FreeSpaceFloorCheckForTest Server::run_free_space_floor_check_for_test(ReapScheduler* scheduler)
    {
        {
            const std::lock_guard<std::mutex> lock(build_census_state_->mutex);
            build_census_state_->reclaim_trigger = scheduler;
        }
        const auto [transition, requested] = run_free_space_floor_check(build_census_state_.get());
        return FreeSpaceFloorCheckForTest{
            .transition = std::string(Orchestrator::free_space_floor_transition_name(transition)), .reclaim_requested = requested};
    }

    void Server::set_backup_status_read_hook_for_test(std::function<void()> hook)
    {
        test_seams_->backup_status_read_hook = std::move(hook);
    }

    bool Server::start_backup_service_for_test(Storage::BackupCommandRunner runner)
    {
        if (!backup_scheduler_ || backup_thread_.joinable())
        {
            return false;
        }
        start_backup_service(std::move(runner));
        return true;
    }

    namespace
    {
        // The resolved storage.backup.* values
        // (RootsConfig) as the Storage-side run settings.
        [[nodiscard]] Storage::BackupRunSettings backup_run_settings_for(const std::string& anchor_path, const std::string& server_backend)
        {
            const Orchestrator::BackupSettingsResolution resolved = resolve_server_backup_settings(anchor_path, server_backend);
            Storage::BackupRunSettings settings;
            settings.enabled = resolved.enabled;
            settings.interval = std::chrono::minutes(resolved.interval_minutes);
            settings.keep = resolved.keep;
            settings.dir = path_from_utf8(resolved.dir);
            settings.quiet_while_gate = resolved.quiet_while_gate;
            settings.command = resolved.command;
            settings.backend = Orchestrator::storage_backend_label(resolved.backend);
            settings.builtin_supported = resolved.builtin_supported;
            settings.builtin_refusal = resolved.builtin_supported ? std::string() : Orchestrator::storage_builtin_backup_refusal(resolved.backend);
            // The command child keeps the configured storage password
            // env NAME (a postgres command maps it to PGPASSWORD); every other inherited KAARNE_* is stripped.
            const auto storage = Orchestrator::resolve_storage_config();
            settings.inherit_env_names.push_back(
                storage && !storage->password_env.empty() ? storage->password_env : Orchestrator::storage_password_env_var_name());
            return settings;
        }
    } // namespace

    Orchestrator::BackupSettingsResolution resolve_server_backup_settings(const std::string& anchor_path, std::string_view server_backend)
    {
        Orchestrator::BackupSettingsResolution out = Orchestrator::resolve_backup_settings(anchor_path);
        if (server_backend.empty())
        {
            return out;
        }
        // The LIVE backend decides, not storage.backend in
        // env/config.json (a Server opened through a storage override need not match them). postgres is
        // the only server backend; an unknown name is still a server backend with no local file.
        out.backend = Orchestrator::parse_storage_backend(std::string(server_backend)).value_or(Orchestrator::StorageBackend::Postgres);
        if (out.backend == Orchestrator::StorageBackend::Sqlite)
        {
            out.backend = Orchestrator::StorageBackend::Postgres;
        }
        out.builtin_supported = false;
        out.enabled_default = false;
        if (out.enabled_source == Orchestrator::RootSource::Default)
        {
            out.enabled = false;
        }
        return out;
    }

    Orchestrator::BackupSettingsResolution Server::backup_settings_now() const
    {
        return resolve_server_backup_settings(
            backup_settings_anchor_.empty() ? resolve_database_path_from_env(kDefaultDatabasePath).path : backup_settings_anchor_,
            backup_server_backend_);
    }

    void Server::start_backup_service(Storage::BackupCommandRunner runner)
    {
        Storage::BackupServiceOptions options;
        // "" for a server backend: its settings never offer the built-in copy, so the path is never opened.
        options.source_db_path = backup_database_path_;
        options.scheduler = backup_scheduler_.get();
        // Re-read at every wake: a Settings PUT (or a hand edit) applies at the next run, no restart.
        options.settings_source = [anchor = backup_settings_anchor_, backend = backup_server_backend_] {
            return backup_run_settings_for(anchor, backend);
        };
        // The same thread runs the
        // superseded-memory retention sweep after each verified copy, on its
        // own connection (PeriodicBackup.hpp); the setting is re-read every
        // run (memory.superseded_retention_days, 0 = keep forever).
        // Not for a server backend -- the sweep opens the sqlite
        // file and only ever follows a verified Kaarne-made copy, which a
        // command-only schedule never makes.
        if (backup_server_backend_.empty())
        {
            options.superseded_retention_days = [] { return Orchestrator::resolve_superseded_retention_days().days; };
        }
        // No TIMER copy STARTS
        // while the machine-wide gate lock exists (storage.backup.
        // quiet_while_gate, default true) -- the same lock dir every gate
        // takes, resolved the same way (RootsConfig's resolve_gate_lock_dir:
        // KAARNE_GATE_LOCK_DIR > config.json gate_lock_dir > build_root()/
        // .gate-lock), re-resolved on every check. Rechecked every 60 s,
        // started anyway after 30 min (BackupStartGate's defaults).
        options.start_gate.description = utf8_string(Orchestrator::resolve_gate_lock_dir().value);
        options.start_gate.held = [] {
            std::error_code ec;
            return std::filesystem::exists(Orchestrator::resolve_gate_lock_dir().value, ec) && !ec;
        };
        options.command_runner = std::move(runner);
        backup_thread_ = std::jthread(Storage::run_backup_service, std::move(options));
    }

    std::uint64_t Server::reap_settings_generation_for_test() const
    {
        return reap_scheduler_ ? reap_scheduler_->generation() : 0;
    }

    // ------------------------------------------------------------------
    // ReapScheduler
    // (see its Server.hpp comment).
    // ------------------------------------------------------------------
    ReapScheduler::ReapScheduler(
        std::function<Clock::duration()> interval_source, Clock::duration first_delay, Clock::duration session_tick_cap) :
        interval_source_(std::move(interval_source)),
        first_delay_(first_delay),
        session_tick_cap_(session_tick_cap),
        start_(Clock::now())
    {
        last_sweep_ = start_;
        last_session_ = start_;
        last_quick_ = start_;
    }

    void ReapScheduler::notify_settings_changed()
    {
        {
            const std::lock_guard lock(mutex_);
            ++generation_;
        }
        cv_.notify_all();
    }

    void ReapScheduler::request_reclaim()
    {
        {
            const std::lock_guard lock(mutex_);
            reclaim_requested_ = true;
        }
        cv_.notify_all();
    }

    std::optional<ReapScheduler::Due> ReapScheduler::wait_next(std::stop_token stop_token)
    {
        while (true)
        {
            // The generation is captured BEFORE the interval is read: a
            // notify that lands after this point is seen by the wait's
            // predicate; one that landed before it wrote config.json before
            // bumping, so the read below already sees the new value.
            std::uint64_t seen = 0;
            {
                const std::lock_guard lock(mutex_);
                seen = generation_;
            }
            // File IO -- never under mutex_. A non-positive interval (only
            // a misbehaving test source could produce one) is floored so a
            // wait can never degenerate into a busy loop.
            const Clock::duration interval = std::max(interval_source_(), Clock::duration{std::chrono::milliseconds{1}});

            std::unique_lock lock(mutex_);
            current_interval_ = interval;
            // The formula lives in deadlines_locked
            // so peek() reports exactly what this wait arms with.
            const Deadlines armed = deadlines_locked(interval);
            const Clock::time_point sweep_at = armed.sweep;
            const Clock::time_point session_at = armed.session_age;
            const Clock::time_point quick_at = armed.quick_chat;
            const Clock::time_point deadline = std::min({sweep_at, session_at, quick_at});

            const bool settings_changed =
                cv_.wait_until(lock, stop_token, deadline, [&] { return generation_ != seen || reclaim_requested_; });
            if (stop_token.stop_requested())
            {
                return std::nullopt;
            }
            if (reclaim_requested_)
            {
                // A reclaim tick asked for by the free-space floor. Other passes that happen to be due
                // at this instant ride along; their anchors move exactly as on a deadline wake.
                reclaim_requested_ = false;
                const Clock::time_point now = Clock::now();
                Due due;
                due.reclaim = true;
                if (now >= sweep_at)
                {
                    due.sweep = true;
                    last_sweep_ = now;
                }
                if (now >= session_at)
                {
                    due.session_age = true;
                    last_session_ = now;
                    session_first_ = false;
                }
                if (now >= quick_at)
                {
                    due.quick_chat = true;
                    last_quick_ = now;
                    quick_first_ = false;
                }
                return due;
            }
            if (settings_changed)
            {
                ++rearms_;
                continue; // re-read the interval and re-arm against the same anchors
            }

            const Clock::time_point now = Clock::now();
            Due due;
            if (now >= sweep_at)
            {
                due.sweep = true;
                last_sweep_ = now;
            }
            if (now >= session_at)
            {
                due.session_age = true;
                last_session_ = now;
                session_first_ = false;
            }
            if (now >= quick_at)
            {
                due.quick_chat = true;
                last_quick_ = now;
                quick_first_ = false;
            }
            if (due.sweep || due.session_age || due.quick_chat)
            {
                return due;
            }
            // Woke before any deadline (spurious) -- wait again.
        }
    }

    ReapScheduler::Clock::duration ReapScheduler::current_interval() const
    {
        const std::lock_guard lock(mutex_);
        return current_interval_;
    }

    std::uint64_t ReapScheduler::generation() const
    {
        const std::lock_guard lock(mutex_);
        return generation_;
    }

    std::uint64_t ReapScheduler::rearm_count() const
    {
        const std::lock_guard lock(mutex_);
        return rearms_;
    }

    // See Server.hpp.
    ReapScheduler::Deadlines ReapScheduler::deadlines_locked(Clock::duration interval) const
    {
        Deadlines d;
        d.interval = interval;
        d.sweep = last_sweep_ + interval;
        d.session_age = session_first_ ? start_ + first_delay_ : last_session_ + std::min(session_tick_cap_, interval);
        d.quick_chat = quick_first_ ? start_ + first_delay_ : last_quick_ + interval;
        return d;
    }

    ReapScheduler::Deadlines ReapScheduler::peek() const
    {
        // File IO (production source) -- never under mutex_, same as wait_next.
        const Clock::duration interval = std::max(interval_source_(), Clock::duration{std::chrono::milliseconds{1}});
        const std::lock_guard lock(mutex_);
        return deadlines_locked(interval);
    }

    NextReapRun next_reap_run(const ReapScheduler::Deadlines& deadlines, bool session_age_on, bool quick_chat_on)
    {
        NextReapRun next;
        next.at = deadlines.sweep;
        if (session_age_on)
        {
            next.at = std::min(next.at, deadlines.session_age);
        }
        if (quick_chat_on)
        {
            next.at = std::min(next.at, deadlines.quick_chat);
        }
        // wait_next marks every pass whose deadline has passed at the wake, so
        // the passes of the next run are those due at or before `at`.
        next.passes.sweep = deadlines.sweep <= next.at;
        next.passes.session_age = session_age_on && deadlines.session_age <= next.at;
        next.passes.quick_chat = quick_chat_on && deadlines.quick_chat <= next.at;
        return next;
    }

    // ------------------------------------------------------------------
    // The reap run
    // log (WriteQueueReapRunSink) and the per-wake recorder seam.
    // ------------------------------------------------------------------
    std::optional<std::int64_t> WriteQueueReapRunSink::begin(
        std::string_view kind, std::string_view trigger, const Storage::ReapRunSettings& settings)
    {
        auto id = queue_
                      .submit([kind = std::string(kind), trigger = std::string(trigger), settings](Storage::Database& db) {
                          return Storage::begin_reap_run(db, kind, trigger, settings);
                      })
                      .get();
        if (!id)
        {
            log("reap-run: START record not written: " + id.error().message);
            return std::nullopt;
        }
        return *id;
    }

    void WriteQueueReapRunSink::finish(
        std::int64_t id, std::string_view status, const Storage::ReapRunCounts& counts, std::int64_t duration_ms,
        std::string_view error_text)
    {
        auto done = queue_
                        .submit([id, status = std::string(status), counts, duration_ms,
                                    error_text = std::string(error_text)](Storage::Database& db) -> std::expected<int, ::kaarne::Error> {
                            if (auto r = Storage::finish_reap_run(db, id, status, counts, duration_ms, error_text); !r)
                            {
                                return std::unexpected(r.error());
                            }
                            return Storage::prune_reap_runs(db, Storage::kReapRunRetention);
                        })
                        .get();
        if (!done)
        {
            log("reap-run: END record for run " + std::to_string(id) + " not written: " + done.error().message);
        }
    }

    void WriteQueueReapRunSink::recover_interrupted()
    {
        auto closed = queue_.submit([](Storage::Database& db) { return Storage::close_interrupted_reap_runs(db); }).get();
        if (!closed)
        {
            log("reap-run: could not close runs left running: " + closed.error().message);
            return;
        }
        if (*closed > 0)
        {
            log("reap-run: " + std::to_string(*closed) + " run(s) left running by the previous daemon closed as interrupted");
        }
    }

    ReapWakeResult run_recorded_reap_wake(
        const ReapScheduler::Due& due, const ReapPassRunners& passes, const ReapRunContext& context, ReapRunSink& sink,
        const std::function<bool()>& should_stop)
    {
        ReapWakeResult result;
        const bool record_quick = due.quick_chat && context.quick_chat_on;
        const bool record_session = due.session_age && context.session_age_on;
        const bool record_sweep = due.sweep;
        for (const auto& [on, name] : {std::pair{record_quick, "quick_chat"}, std::pair{record_session, "session_age"},
                                       std::pair{record_sweep, "sweep"}})
        {
            if (on)
            {
                result.kind += (result.kind.empty() ? "" : "+") + std::string(name);
            }
        }

        const auto started = std::chrono::steady_clock::now();
        if (!result.kind.empty())
        {
            result.run_id = sink.begin(result.kind, context.trigger, context.settings);
        }

        std::vector<std::string> error_messages;
        const auto add = [&result, &error_messages](const ReapPassOutcome& outcome) {
            auto& c = result.counts;
            c.worktrees_reaped += outcome.counts.worktrees_reaped;
            c.worktrees_held += outcome.counts.worktrees_held;
            c.worktrees_young += outcome.counts.worktrees_young;
            c.build_dirs_reaped += outcome.counts.build_dirs_reaped;
            c.build_dirs_skipped += outcome.counts.build_dirs_skipped;
            c.scratch_dirs_reaped += outcome.counts.scratch_dirs_reaped;
            c.bytes_freed += outcome.counts.bytes_freed;
            c.errors += outcome.counts.errors + static_cast<int>(outcome.errors.size());
            error_messages.insert(error_messages.end(), outcome.errors.begin(), outcome.errors.end());
        };
        const auto stop_now = [&should_stop] { return should_stop && should_stop(); };

        // Same order of passes per wake as the thread always had: quick-chat,
        // session-age, then the sweep; a stop between passes ends the wake.
        for (const auto& [is_due, runner] : {std::pair{due.quick_chat, &passes.quick_chat},
                                             std::pair{due.session_age, &passes.session_age}, std::pair{due.sweep, &passes.sweep}})
        {
            if (!is_due)
            {
                continue;
            }
            if (*runner)
            {
                add((*runner)());
            }
            if (stop_now())
            {
                result.stopped = true;
                break;
            }
        }

        if (!result.run_id)
        {
            return result;
        }
        result.status = result.stopped ? "interrupted" : (result.counts.errors > 0 ? "error" : "ok");
        std::string error_text;
        for (std::size_t i = 0; i < error_messages.size() && i < 3; ++i)
        {
            error_text += (error_text.empty() ? "" : "; ") + error_messages[i];
        }
        if (error_messages.size() > 3)
        {
            error_text += "; +" + std::to_string(error_messages.size() - 3) + " more";
        }
        if (error_text.size() > 1000)
        {
            error_text.resize(1000);
        }
        const auto duration_ms =
            std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started).count();
        sink.finish(*result.run_id, result.status, result.counts, static_cast<std::int64_t>(duration_ms), error_text);
        return result;
    }

    void Server::start_memory_context_service()
    {
        // See memory_context_service_
        // (Server.hpp) and CodexMemoryContext.hpp. Idempotent.
        if (memory_context_service_ || !agent_session_registry_)
        {
            return;
        }
        memory_context_service_ = std::make_shared<MemoryContextService>(
            [this](const Orchestrator::MemoryContextRequest& request, const std::function<bool()>& still_wanted)
                -> std::expected<Orchestrator::MemoryContext, Error> {
                // Taken like any route: the service thread holds no other lock
                // and the handlers release it around their write-queue waits.
                const ScopedMutexHoldTimer lock(*dispatch_mutex_, "codex memory context", dispatch_holder_.get());
                if (!still_wanted())
                {
                    return Orchestrator::MemoryContext{}; // the turn already left without it
                }
                auto deps = tool_deps();
                deps.dispatch_mutex_held_by_caller = dispatch_mutex_.get();
                deps.dispatch_holder_for_caller = dispatch_holder_.get();
                return codex_memory_context(deps, request);
            });
        agent_session_registry_->set_memory_context_provider(memory_context_service_->provider());
    }

    void Server::ensure_transcript_drain_started()
    {
        if (transcript_drain_started_)
        {
            return;
        }
        transcript_drain_started_ = true;
        // write_queue_
        // is constructed eagerly now (Server::Server()) — no more
        // ensure_write_queue_started() to call first; write_queue_.get()
        // below is always already valid.
        transcript_drain_thread_ = std::jthread(
            run_transcript_drain, dispatch_mutex_.get(), write_queue_.get(), agent_session_registry_.get(), kTranscriptDrainInterval,
            &external_session_id_pending_capture_, this);
    }

    int Server::run()
    {
        write_lifecycle_log("started transport=stdio");
        ensure_transcript_drain_started();
        std::string line;
        while (std::getline(std::cin, line))
        {
            if (line.empty())
            {
                continue;
            }

            auto request = Request::parse(line);
            if (!request)
            {
                // The id isn't known if parsing failed this early — JSON-RPC
                // permits a null id specifically for this case.
                const Response response = Response::failure(nlohmann::json(nullptr), request.error());
                std::cout << response.to_json().dump() << std::endl;
                continue;
            }

            if (auto response = dispatch(*request, CallContext{}); response.has_value())
            {
                std::cout << response->to_json().dump() << std::endl;
            }
        }

        // Reaching here means std::getline failed — normally stdin EOF
        // (the parent process closed the pipe), a clean stop by this
        // loop's own definition. An abrupt kill (taskkill, SIGKILL, power
        // loss) never reaches this line at all — that gap is the known,
        // documented limitation this pass doesn't attempt to close (see
        // Server.hpp's own comment on write_lifecycle_log).
        write_lifecycle_log("stopped transport=stdio reason=stdin_closed");
        return 0;
    }

    std::optional<Response> Server::dispatch(const Request& request, const CallContext& context)
    {
        // The whole synchronous body of a tool call
        // serializes across httplib worker threads — stdio's own loop was
        // always effectively serial, and nothing in Storage was audited
        // for two dispatches running at once. A handler that spawns a
        // background thread (index_directory) returns from THIS function
        // immediately either way, so that work stays concurrent with the
        // next dispatch; only the synchronous part is locked.
        //
        // label names the actual tool (and its `action`
        // argument, since the grouped-tool convention means "name"
        // alone is often just "work"/"session"/etc.) so a long-hold
        // warning says WHICH tool call held the lock, not just that
        // "tools/call" (true for nearly every request) did.
        std::string dispatch_lock_label = request.method;
        if (request.method == "tools/call")
        {
            dispatch_lock_label += " name=" + request.params.value("name", std::string("?"));
            const auto arguments = request.params.value("arguments", nlohmann::json::object());
            if (arguments.is_object() && arguments.contains("action") && arguments.at("action").is_string())
            {
                dispatch_lock_label += " action=" + arguments.at("action").get<std::string>();
            }
        }
        const ScopedMutexHoldTimer dispatch_lock(*dispatch_mutex_, dispatch_lock_label, dispatch_holder_.get());

        if (request.method == "notifications/initialized")
        {
            // Pure notification — nothing to do yet, never a response.
            return std::nullopt;
        }

        if (request.method == "initialize")
        {
            if (request.is_notification())
            {
                return std::nullopt;
            }
            return Response::success(request.id, handle_initialize(request));
        }

        if (request.method == "tools/list")
        {
            if (request.is_notification())
            {
                return std::nullopt;
            }
            return Response::success(request.id, handle_tools_list(request));
        }

        if (request.method == "tools/call")
        {
            auto result = handle_tools_call(request, context);
            if (request.is_notification())
            {
                return std::nullopt;
            }
            if (!result)
            {
                return Response::failure(request.id, result.error());
            }
            return Response::success(request.id, std::move(*result));
        }

        if (request.is_notification())
        {
            // Unknown notifications are silently ignored per JSON-RPC 2.0.
            return std::nullopt;
        }
        return Response::failure(request.id, make_method_not_found(request.method));
    }

    nlohmann::json Server::handle_initialize(const Request& /*request*/)
    {
        return nlohmann::json{
            {"protocolVersion", kProtocolVersion},
            {"capabilities", nlohmann::json{{"tools", nlohmann::json::object()}}},
            // The name MCP clients are told is the product's command name.
            {"serverInfo", nlohmann::json{{"name", std::string(Brand::kProductName)}, {"version", "0.0.1"}}},
        };
    }

    const std::vector<Server::Tool>& Server::tool_registry()
    {
        // A pure function of a static local,
        // same as always — just populated via the CMake-generated
        // Tools::register_all now instead of an inline literal. The
        // composed list (which tool groups, in what order) is decided
        // entirely by CMake's KAARNE_TOOL_GROUPS, not by anything written
        // here.
        static const std::vector<Tool> tools = [] {
            std::vector<Tool> t;
            Tools::register_all(t);
            return t;
        }();
        return tools;
    }

    nlohmann::json Server::handle_tools_list(const Request& /*request*/)
    {
        nlohmann::json tools_json = nlohmann::json::array();
        for (const auto& tool : tool_registry())
        {
            tools_json.push_back(nlohmann::json{
                {"name", std::string(tool.name)},
                {"description", std::string(tool.description)},
                {"inputSchema", tool.input_schema},
            });
        }
        return nlohmann::json{{"tools", tools_json}};
    }

    namespace
    {
        // A per-session process whose .mcp.json bound it to another database finds no row for its
        // own session id and answered every call as if nothing existed. The note names the database it opened; `first` is
        // true once per (session id, database) per process (the one stderr/log line). Once the row is seen it is never
        // looked up again. Never a refusal: a child's first call can race its launch row ("yet").
        struct OwnRowNote
        {
            std::string text;
            bool first = false;
        };

        [[nodiscard]] OwnRowNote missing_own_session_row_note(
            Storage::Database& db, const std::optional<std::string>& own_agent_session_id, const std::string& database_display)
        {
            if (!own_agent_session_id)
            {
                return {};
            }
            static std::mutex mutex;
            static std::unordered_set<std::string> seen;
            static std::unordered_set<std::string> reported;
            const std::string key = *own_agent_session_id + "\n" + database_display;
            {
                const std::lock_guard lock(mutex);
                if (seen.contains(key))
                {
                    return {};
                }
            }
            const auto row = Storage::get_agent_session(db, *own_agent_session_id);
            if (!row)
            {
                return {}; // a read error says nothing about the binding; the tool reports its own
            }
            const std::lock_guard lock(mutex);
            if (row->has_value())
            {
                seen.insert(key);
                return {};
            }
            return {std::string(Brand::kProductName) + ": no agent_session row (yet) for this session (" + *own_agent_session_id
                        + ") in the database this MCP process opened, " + database_display
                        + " -- if it persists, this session's .mcp.json binds it to the wrong database (check env.KAARNE_REPO_ROOT)",
                reported.insert(key).second};
        }

        [[nodiscard]] std::expected<nlohmann::json, Error> with_own_row_note(std::expected<nlohmann::json, Error> result, const std::string& note)
        {
            if (note.empty())
            {
                return result;
            }
            if (!result)
            {
                result.error().message += " -- " + note;
            }
            else if (result->is_object() && result->value("isError", false) && result->contains("content") && result->at("content").is_array())
            {
                (*result)["content"].push_back(nlohmann::json{{"type", "text"}, {"text", note}});
            }
            return result;
        }
    } // namespace

    std::expected<nlohmann::json, Error> Server::handle_tools_call(const Request& request, const CallContext& context)
    {
        // require_field's generic code isn't meaningful here — remap to
        // InvalidParams while keeping its message (distinguishes "missing"
        // from "wrong type", more informative than a single generic string).
        auto tool_name = Tools::invalid_params(require_field<std::string>(request.params, "name"));
        if (!tool_name)
        {
            return std::unexpected(std::move(tool_name).error());
        }

        const auto arguments = request.params.value("arguments", nlohmann::json::object());

        for (const auto& tool : tool_registry())
        {
            if (tool.name == *tool_name)
            {
                std::string own_row_note;
                if (own_agent_session_id_)
                {
                    std::error_code absolute_ec;
                    const std::filesystem::path opened = std::filesystem::absolute(path_from_utf8(database_path_), absolute_ec);
                    const std::string display = database_target_ ? *database_target_
                        : database_path_ == ":memory:" || absolute_ec ? database_path_
                                                                       : utf8_string(opened.lexically_normal());
                    const OwnRowNote note = missing_own_session_row_note(db(), own_agent_session_id_, display);
                    if (note.first)
                    {
                        std::cerr << note.text << std::endl;
                        write_lifecycle_log(note.text);
                    }
                    own_row_note = note.text;
                }
                if (auto allowed = enforce_tool_call_gates(db(), own_agent_session_id_, tool, arguments, context); !allowed)
                {
                    return with_own_row_note(std::unexpected(std::move(allowed).error()), own_row_note);
                }
                auto deps = tool_deps();
                // Safe to set here (unlike inside
                // tool_deps() itself — see ToolDeps::dispatch_mutex_held_by_caller's
                // own comment for why) because this call site is, BY
                // CONSTRUCTION, only ever reached from Server::dispatch's
                // own dispatch_lock scope (this method is private,
                // called from exactly one place) — dispatch_mutex_ is
                // therefore guaranteed held by this same thread right
                // now.
                deps.dispatch_mutex_held_by_caller = dispatch_mutex_.get();
                deps.dispatch_holder_for_caller = dispatch_holder_.get();
                // Root cause: kaarne-crash.log
                // caught a live SEH 0xE06D7363 (MSVC's generic "a C++
                // exception unwound past every handler" code) killing this
                // exact process mid-session — std::terminate by way of no
                // catch anywhere between here and main(). The project's
                // documented error-handling decision ("catch/
                // translate at boundaries only," std::expected as the
                // primary mechanism, exceptions handled by validating
                // inputs rather than by blanket catching) is the right
                // *design* for each handler's own internal logic, but it
                // was never actually a *guarantee* — one missed .at()/
                // .get<>() type mismatch, stoi, filesystem_error, or
                // third-party throw in any one of the 20+ tool handlers
                // reaches here and previously took the ENTIRE stdio
                // process down with it, silently orphaning every other
                // in-flight session this same process's in-memory
                // AgentSessionRegistry was tracking.
                // This is the one boundary that can
                // stop a single bad request/handler bug from being a
                // whole-process, whole-registry outage: translate an
                // escaping exception into an ordinary JSON-RPC error
                // response for THIS call only, exactly like any other
                // handler failure, rather than let it propagate into
                // dispatch()/run() and std::terminate. Not a replacement
                // for the per-handler validation discipline — a safety
                // net for when that discipline has a gap.
                try
                {
                    auto handled = tool.handler(deps, arguments, context);
                    // A call that named a renamed workspace slug worked through rename_map;
                    // its answer says the new slug once.
                    if (handled)
                    {
                        Tools::note_renamed_workspace_argument(db(), arguments, *handled);
                    }
                    return with_own_row_note(std::move(handled), own_row_note);
                }
                catch (const std::exception& e)
                {
                    return with_own_row_note(std::unexpected(make_internal_error(
                        "tool \"" + std::string(tool.name) + "\" threw an uncaught exception: " + e.what())), own_row_note);
                }
                catch (...)
                {
                    return with_own_row_note(std::unexpected(
                        make_internal_error("tool \"" + std::string(tool.name) + "\" threw a non-std exception")), own_row_note);
                }
            }
        }

        return std::unexpected(make_tool_not_found(*tool_name));
    }

    std::expected<void, Error> Server::enforce_tool_call_gates(
        Storage::Database& db, const std::optional<std::string>& own_agent_session_id, const Tool& tool, const nlohmann::json& arguments,
        const CallContext& context)
    {
        // Same order handle_tools_call always used: allowedTools first,
        // then the role floor (either can refuse; the first refusal wins,
        // so a caller sees the same text whichever path reached here).
        if (auto allowed = enforce_allowed_tools(db, own_agent_session_id, tool); !allowed)
        {
            return allowed;
        }
        return enforce_role(db, tool, arguments, context);
    }

    std::expected<void, Error> Server::enforce_allowed_tools(
        Storage::Database& db, const std::optional<std::string>& own_agent_session_id, const Tool& tool)
    {
        // Roles as
        // actual permission gates: agent_profile.allowed_tools_json existed
        // in schema but was never read anywhere until now. own_agent_
        // session_id_ set means this whole Server process IS a spawned
        // session (KAARNE_AGENT_SESSION_ID, read once at Server::create) —
        // the bare operator (nullopt here, over stdio or HTTP alike) has no
        // delegation tree to scope against and always passes, same
        // exemption enforce_role's own operator check and orchestrator
        // delete's depth-scoped caller check both already give it.
        if (!own_agent_session_id)
        {
            return {};
        }

        auto own_session = Storage::get_agent_session(db, *own_agent_session_id);
        if (!own_session)
        {
            return std::unexpected(make_internal_error(own_session.error().message));
        }
        // No row for this id: the launch writes its row only once the spawn
        // succeeded, so a child's very first call can race it -- nothing to
        // enforce yet (and every gate below this denies an unknown session
        // anyway). A row with no `role` and no binding is an ad-hoc/raw-args
        // launch: full tool list, as before.
        if (!own_session->has_value())
        {
            return {};
        }

        // FAIL-CLOSED: the allowed
        // tools come from the session's OWN immutable launch binding (or, for
        // a pre-v98 row, the frozen legacy_role_alias) -- never the live
        // profile by name. A role whose binding cannot be resolved (its
        // profile was missing at the migration, a revision is missing or
        // corrupt) is REFUSED every tool, so a renamed or
        // deleted profile never gives such a session full trust.
        auto authority = session_authority(db, own_session->value());
        if (!authority)
        {
            return std::unexpected(make_internal_error(authority.error().message));
        }
        if (authority->state == SessionAuthority::State::NoPolicy)
        {
            return {};
        }
        if (authority->unresolved())
        {
            return std::unexpected(make_forbidden(
                "this session's role binding cannot be resolved (" + authority->reason +
                ") -- every tool is refused (fail-closed); an owner restores the profile/revision "
                "or relaunches the session"));
        }
        const std::string& allowed_tools_json = authority->binding.policy_revision.allowed_tools_json;
        if (allowed_tools_json.empty())
        {
            return {};
        }

        nlohmann::json allowed_tools;
        try
        {
            allowed_tools = nlohmann::json::parse(allowed_tools_json);
        }
        catch (const nlohmann::json::exception&)
        {
            // A corrupt stored list fails CLOSED now: the revision
            // is immutable, so nothing at call time can repair it.
            return std::unexpected(make_forbidden(
                "this session's policy revision carries an unreadable allowedTools list -- every tool is refused "
                "(fail-closed)"));
        }
        if (!allowed_tools.is_array())
        {
            return std::unexpected(make_forbidden(
                "this session's policy revision carries an allowedTools value that is not a list -- every tool is refused "
                "(fail-closed)"));
        }

        for (const auto& entry : allowed_tools)
        {
            if (entry.is_string() && entry.get<std::string>() == tool.name)
            {
                return {};
            }
        }

        return std::unexpected(make_forbidden(
            "role \"" + own_session->value().role + "\" is not permitted to call tool \"" + std::string(tool.name) + "\" (see its allowedTools)"));
    }

    std::expected<void, Error> Server::enforce_role(Storage::Database& db, const Tool& tool, const nlohmann::json& arguments, const CallContext& context)
    {
        // The operator (stdio, or --add-principal) always passes — see
        // CallContext.hpp: absence is the honest representation of "the
        // person at the keyboard of the machine that owns the database,"
        // not a role to be checked against. Every HTTP caller reaches this
        // with a real principal — the bearer-token check in HttpServer.cpp
        // already guarantees that before dispatch() ever runs.
        if (!context.principal)
        {
            return {};
        }

        std::optional<Storage::Role> required = tool.min_role;
        // ToolAction replaces the older
        // min_role_for_arguments lambdas: for an action-dispatched tool
        // the effective requirement is the matched action's own min_role,
        // read from the same registration data the dispatcher itself uses
        // — this function stays generic dispatch policy. A missing or
        // unknown `action` falls back to the tool floor; the handler is
        // what produces the real InvalidParams error for it (checking the
        // floor first means a caller below it gets Forbidden rather than
        // a free probe of the action vocabulary — same information the
        // tools/list schema already publishes, so nothing leaks either
        // way).
        if (!tool.actions.empty() && arguments.contains("action") && arguments.at("action").is_string())
        {
            const auto action_name = arguments.at("action").get<std::string>();
            for (const auto& action : tool.actions)
            {
                if (action.name == action_name)
                {
                    if (action.min_role)
                    {
                        required = action.min_role;
                    }
                    break;
                }
            }
        }

        if (!required)
        {
            return {}; // ping — authenticated is enough, no role needed
        }

        auto highest = Storage::highest_role(db, context.principal->principal_id);
        if (!highest)
        {
            return std::unexpected(make_internal_error(highest.error().message));
        }
        if (!*highest || **highest < *required)
        {
            return std::unexpected(make_forbidden(
                std::string(tool.name) + " requires role \"" + std::string(Storage::role_to_string(*required)) + "\" or higher"));
        }
        return {};
    }

    Server::ToolHandler Server::make_action_dispatcher(std::string_view tool_name, std::vector<ToolAction> actions)
    {
        // The valid-action list, spelled once for both failure messages:
        // `"export" or "import"` for two actions, `"touch", "digest", or
        // "recall"` for three-plus (Oxford comma) — byte-identical to the
        // hand-written messages the memory/session dispatchers produced
        // before this refactor, so no test or caller sees a text change.
        std::string valid_list;
        for (std::size_t i = 0; i < actions.size(); ++i)
        {
            if (i > 0)
            {
                valid_list += actions.size() == 2 ? " or " : (i + 1 == actions.size() ? ", or " : ", ");
            }
            valid_list += '"';
            valid_list += actions[i].name;
            valid_list += '"';
        }

        return [tool_name, actions = std::move(actions), valid_list = std::move(valid_list)](
                   ToolDeps& deps, const nlohmann::json& arguments, const CallContext& context) -> std::expected<nlohmann::json, Error> {
            if (!arguments.contains("action") || !arguments.at("action").is_string())
            {
                return std::unexpected(Error{
                    .code = ErrorCode::InvalidParams,
                    .message = std::string(tool_name) + " requires a string `action` argument (" + valid_list + ")",
                });
            }
            const auto action_name = arguments.at("action").get<std::string>();
            for (const auto& action : actions)
            {
                if (action.name != action_name)
                {
                    continue;
                }
                if (action.stdio_only && context.transport == CallContext::Transport::Http)
                {
                    std::string message = std::string(tool_name) + " action=\"" + action_name + "\" cannot run over HTTP";
                    if (!action.stdio_only_hint.empty())
                    {
                        message += " — ";
                        message += action.stdio_only_hint;
                    }
                    return std::unexpected(Error{.code = ErrorCode::InvalidParams, .message = std::move(message)});
                }
                return action.handler(deps, arguments, context);
            }
            return std::unexpected(Error{
                .code = ErrorCode::InvalidParams,
                .message = std::string(tool_name) + ": `action` must be " + valid_list,
            });
        };
    }

    void Server::run_directory_worker(std::stop_token stop_token, DirectoryQueueState* queue)
    {
        // Byte-for-byte the ingest worker's loop shape below: strictly
        // FIFO, drains whatever is still queued at shutdown rather than
        // abandoning it (a running job winds down file-granularly via
        // request_cancel_all first).
        while (true)
        {
            // `queued` (job + its provider keep-alive) lives
            // until run_directory_index returns.
            QueuedDirectoryJob queued;
            std::function<void(std::string_view)> fault_hook; // test seam; empty in production
            {
                std::unique_lock lock(queue->mutex);
                queue->cv.wait(lock, stop_token, [queue] { return !queue->jobs.empty(); });
                if (queue->jobs.empty())
                {
                    return; // stop requested and nothing left to drain
                }
                queued = std::move(queue->jobs.front());
                queue->jobs.pop_front();
                fault_hook = queue->fault_hook;
            }
            // The job runs inside a loop-boundary catch -- it takes dispatch_mutex_ per file, and an
            // exception escaping this thread would end the process. Decision: fail that job, keep the worker.
            Tasks::TaskRegistry* const registry = queued.job.registry;
            std::string task_id;
            char failure[256] = {};
            // The content profile of the repo this run indexed is refreshed
            // when the run ends (finished, failed, cancelled or thrown alike: the files it stored are what the share
            // reads). Taken just before the job moves, once the hold check let the run go: a job the hold refused
            // never ran and `continue`s past the refresh; a throw before this point leaves profile_queue null.
            std::string profile_repo;
            Storage::WriteQueue* profile_queue = nullptr;
            try
            {
                task_id = queued.job.task_id;
                // A repo a job holds is not touched (the task reads failed, "job <id> in progress").
                if (refused_by_job_hold(queued.job.write_queue, queued.job.registry, queued.job.task_id, queued.job.repo_label, &Server::write_lifecycle_log))
                {
                    continue;
                }
                profile_repo = queued.job.repo_label;
                profile_queue = queued.job.write_queue;
                if (fault_hook)
                {
                    fault_hook("directory-index"); // test seam (production never sets it): a throw inside the run
                }
                Indexing::run_directory_index(std::move(queued.job));
            }
            catch (const std::bad_alloc&)
            {
                std::snprintf(failure, sizeof(failure), "%s", "std::bad_alloc");
            }
            catch (const std::exception& error)
            {
                std::snprintf(failure, sizeof(failure), "%s", error.what());
            }
            catch (...)
            {
                std::snprintf(failure, sizeof(failure), "%s", "non-std exception");
            }
            if (failure[0] != 0)
            {
                note_index_job_exception(registry, task_id, "directory-index", failure, &Server::write_lifecycle_log);
            }
            if (profile_queue != nullptr)
            {
                // Written through the write queue, off this worker's own thread of work. Best-effort and inside its
                // own catch: the loop boundary above holds for the post too (nothing escapes this thread).
                try
                {
                    profile_queue->post(
                        [profile_repo](Storage::Database& db) -> std::expected<void, Error> {
                            auto repo_id = Storage::find_repo_id(db, profile_repo);
                            if (!repo_id)
                            {
                                return std::unexpected(repo_id.error());
                            }
                            if (!*repo_id)
                            {
                                return {};
                            }
                            auto refreshed = Build::refresh_content_profile(db, **repo_id);
                            if (!refreshed)
                            {
                                return std::unexpected(refreshed.error());
                            }
                            return {};
                        },
                        [profile_repo](const Error& error) {
                            write_lifecycle_log("content-profile-refresh-failed repo=" + profile_repo + " message=" + error.message);
                        },
                        "index run end content-profile refresh");
                }
                catch (...)
                {
                    try
                    {
                        write_lifecycle_log("content-profile-refresh-failed repo=" + profile_repo + " message=the post threw");
                    }
                    catch (...)
                    {
                    }
                }
            }
        }
    }

    void Server::run_ingest_worker(std::stop_token stop_token, IngestQueueState* queue)
    {
        while (true)
        {
            QueuedIngestJob queued; // job + provider keep-alive, held until the job returns
            {
                std::unique_lock lock(queue->mutex);
                queue->cv.wait(lock, stop_token, [queue] { return !queue->jobs.empty(); });
                if (queue->jobs.empty())
                {
                    return; // stop requested and nothing left to drain
                }
                queued = std::move(queue->jobs.front());
                queue->jobs.pop_front();
            }
            // Same loop-boundary catch as the directory worker above (fail that job, keep the worker).
            Tasks::TaskRegistry* const registry = queued.job.registry;
            std::string task_id;
            char failure[256] = {};
            try
            {
                task_id = queued.job.task_id;
                // The same last check as the directory worker above.
                if (refused_by_job_hold(queued.job.write_queue, queued.job.registry, queued.job.task_id, queued.job.repo_root, &Server::write_lifecycle_log))
                {
                    continue;
                }
                Indexing::run_remote_ingest(std::move(queued.job));
            }
            catch (const std::bad_alloc&)
            {
                std::snprintf(failure, sizeof(failure), "%s", "std::bad_alloc");
            }
            catch (const std::exception& error)
            {
                std::snprintf(failure, sizeof(failure), "%s", error.what());
            }
            catch (...)
            {
                std::snprintf(failure, sizeof(failure), "%s", "non-std exception");
            }
            if (failure[0] != 0)
            {
                note_index_job_exception(registry, task_id, "remote-ingest", failure, &Server::write_lifecycle_log);
            }
        }
    }

    // build_profile_refresh_thread_'s own body (Server.hpp declaration
    // comment has the full defect/design writeup). Byte-for-byte the same
    // FIFO wait/pop shape as run_directory_worker/run_ingest_worker just
    // above, with one addition: the scan (Build::resolve_build_profile_
    // bounded) runs RIGHT HERE, on this dedicated worker thread, never on
    // WriteQueue's writer thread — only the cheap Build::cache_build_
    // profile write goes through write_queue->post(). `write_queue` is a
    // raw pointer (write_queue_.get(), see this function's own construction
    // call site) — heap-stable for this Server's whole lifetime, same
    // contract run_hang_watchdog already relies on for the identical
    // member.
    //
    // Test seam: Build::increment_background_build_profile_refresh_count_
    // for_test() is bumped the instant a job is popped, before the
    // (possibly seam-slowed, Build::slow_secondary_scan_for_test()) scan
    // starts — lets a test wait for "a refresh has genuinely started" the
    // same way Storage::hang_watchdog_sample_count_for_test() already does
    // for the hang watchdog (tests/hang_watchdog_shutdown_test.cpp), and
    // lets a dedupe test assert exactly how many refreshes actually ran.
    void Server::run_build_profile_refresh_worker(
        std::stop_token stop_token, BuildProfileRefreshQueueState* queue, Storage::WriteQueue* write_queue)
    {
        while (true)
        {
            BuildProfileRefreshJob job;
            {
                std::unique_lock lock(queue->mutex);
                queue->cv.wait(lock, stop_token, [queue] { return !queue->jobs.empty(); });
                if (queue->jobs.empty())
                {
                    return; // stop requested and nothing left to drain
                }
                job = std::move(queue->jobs.front());
                queue->jobs.pop_front();
            }

            Build::increment_background_build_profile_refresh_count_for_test();
            auto refreshed = Build::resolve_build_profile_bounded(
                job.repoRoot, Build::background_build_profile_scan_deadline());

            write_queue->post(
                [repo_id = job.repoId, profile = refreshed.profile](Storage::Database& db) {
                    return Build::cache_build_profile(db, repo_id, profile);
                },
                [repo_id = job.repoId](const Error& error) {
                    write_lifecycle_log(
                        "build-profile-background-refresh-failed repo_id=" + std::to_string(repo_id)
                        + " code=" + std::to_string(error.code) + " message=" + error.message);
                },
                "GET /api/repos/:id background build-profile refresh");

            // Dedupe release: a future truncated request for this repo may
            // now schedule another refresh, now that this one is done.
            {
                const std::lock_guard<std::mutex> lock(queue->mutex);
                queue->inFlight.erase(job.repoId);
            }
        }
    }

    // See build_profile_refresh_queue_'s
    // own Server.hpp comment for the full dedupe design. Takes the mutex
    // ONCE: inFlight's own insert() return value tells us in the same
    // critical section whether this repo id was already present, so there
    // is no separate "check, then lock again to insert" window a second
    // caller could race through.
    void Server::request_build_profile_refresh(std::filesystem::path repo_root, std::int64_t repo_id)
    {
        {
            const std::lock_guard<std::mutex> lock(build_profile_refresh_queue_->mutex);
            if (!build_profile_refresh_queue_->inFlight.insert(repo_id).second)
            {
                return; // already queued or running -- dedupe
            }
            build_profile_refresh_queue_->jobs.push_back(
                BuildProfileRefreshJob{.repoRoot = std::move(repo_root), .repoId = repo_id});
        }
        build_profile_refresh_queue_->cv.notify_one();
    }

    // The daily pass runs in the
    // dashboard process — see this method's own Server.hpp declaration
    // comment for the no-`this` lifetime reasoning; same interruptible-
    // sleep-first shape as Storage::run_periodic_backup (PeriodicBackup.cpp).
    // One reclaim listing over the folder census the
    // refresher last persisted: fresh session rows, active build jobs, the gate owner, the process table,
    // the switches; the listing goes to the log and into census_state (census.json `reclaim`). Runs on the
    // reap thread with its own DB connection; never dispatch_mutex_, never AgentSessionRegistry.
    void Server::run_reclaim_listing_tick(Storage::Database& db, BuildCensusState* census_state, const std::function<bool()>& should_stop)
    {
        std::shared_ptr<const Orchestrator::FolderCensus> folders;
        {
            const std::lock_guard<std::mutex> census_lock(census_state->mutex);
            if (census_state->census)
            {
                folders = census_state->census->folders;
            }
        }
        if (!folders)
        {
            write_lifecycle_log("reclaim-listing: no folder census yet -- nothing listed this tick");
            return;
        }
        auto records = Orchestrator::load_session_age_records(db);
        if (!records)
        {
            write_lifecycle_log("reclaim-listing skipped: could not read agent_session rows: " + records.error().message);
            return;
        }
        Orchestrator::ReclaimContext context;
        context.roots = Orchestrator::resolve_folder_census_roots(census_state->database_path);
        context.records = std::move(*records);
        auto active_jobs = Orchestrator::load_active_build_jobs(db);
        if (!active_jobs)
        {
            write_lifecycle_log("reclaim-listing: could not read build_job rows (every job-temp folder is kept): " + active_jobs.error().message);
        }
        context.live = Orchestrator::gather_reclaim_live_signals(context.roots.build_root,
            active_jobs ? std::make_optional(std::move(*active_jobs)) : std::nullopt);
        context.switches = Orchestrator::resolve_reclaim_switches();
        context.now = std::chrono::system_clock::now();
        auto listing = std::make_shared<Orchestrator::ReclaimListing>(Orchestrator::build_reclaim_listing(*folders, context));
        // The budget over every census entry except
        // evidence, and the free-space floor of the build root's and the database's volumes. Neither widens the
        // set below: the removal is still exactly the switched-on reclaim rows; under pressure it walks the
        // budget's eviction order.
        const Orchestrator::FreeSpaceFloorStatus floor = Orchestrator::read_free_space_floor(census_state->database_path);
        listing->budget = Orchestrator::build_reclaim_budget(*listing, Orchestrator::resolve_reclaim_budget_bytes().bytes, floor);
        std::optional<std::chrono::system_clock::time_point> breach_since;
        std::uint64_t breach_ordinal = 0;
        auto floor_transition = Orchestrator::FreeSpaceFloorMonitor::Transition::None;
        {
            const std::lock_guard<std::mutex> census_lock(census_state->mutex);
            floor_transition = census_state->floor_monitor.observe(floor, context.now);
            breach_since = census_state->floor_monitor.breach_since();
            breach_ordinal = census_state->floor_monitor.breaches();
        }
        if (floor_transition != Orchestrator::FreeSpaceFloorMonitor::Transition::None)
        {
            write_lifecycle_log("free-space-floor " + std::string(Orchestrator::free_space_floor_transition_name(floor_transition)) +
                " (reclaim tick): " + Orchestrator::format_free_space_floor_line(floor));
        }
        // Removal: only rows whose kind's switch is on (all off by default -- then this never runs). Every
        // delete re-reads the rows, the live signals and the folder itself first (execute_reclaim_listing).
        if (listing->reclaim_now.entries > 0)
        {
            Orchestrator::ReclaimRemovalHooks hooks;
            hooks.refresh_records = [&db]() -> std::optional<std::vector<Orchestrator::SessionAgeRecord>> {
                auto fresh = Orchestrator::load_session_age_records(db);
                if (!fresh)
                {
                    return std::nullopt;
                }
                return std::move(*fresh);
            };
            const std::filesystem::path build_root = context.roots.build_root;
            hooks.refresh_live = [&db, build_root]() -> std::optional<Orchestrator::ReclaimLiveSignals> {
                auto jobs = Orchestrator::load_active_build_jobs(db);
                if (!jobs)
                {
                    return std::nullopt;
                }
                return Orchestrator::gather_reclaim_live_signals(build_root, std::move(*jobs));
            };
            hooks.now = [] { return std::chrono::system_clock::now(); };
            hooks.should_stop = should_stop;
            Orchestrator::execute_reclaim_listing(*listing, context, hooks);
        }
        for (const auto& line : Orchestrator::format_reclaim_log_lines(*listing))
        {
            write_lifecycle_log(line);
        }
        // below the floor the instance's admins hear about it once per breach (a daemon Inbox thread keyed by the
        // breach's start). Best-effort: a failed write is logged, never
        // retried in a loop, and never stops the listing from being stored.
        if (floor.below && breach_since)
        {
            const std::string summary = "removed " + std::to_string(listing->removed.entries) + " folder(s), " +
                Orchestrator::format_free_space_bytes(listing->removed.bytes) + "; with every switch on it would reclaim " +
                std::to_string(listing->would_reclaim.entries) + " folder(s), " +
                Orchestrator::format_free_space_bytes(listing->would_reclaim.bytes) + "; switches: " +
                Orchestrator::format_reclaim_switches(listing->switches) + ".";
            const std::string key = Orchestrator::free_space_floor_notice_key(*breach_since, breach_ordinal);
            auto workspaces = Storage::list_workspaces(db);
            if (!workspaces || workspaces->empty())
            {
                write_lifecycle_log("free-space-floor notice not sent: no workspace to post it in" +
                    (workspaces ? std::string() : ": " + workspaces.error().message));
            }
            else
            {
                std::int64_t workspace_id = workspaces->front().workspace_id;
                for (const auto& workspace : *workspaces)
                {
                    workspace_id = std::min(workspace_id, workspace.workspace_id);
                }
                auto told = Storage::tell_user_once(db, workspace_id, 0, key, "Kaarne daemon (free-space floor)",
                    Orchestrator::free_space_floor_notice_text(floor, summary));
                if (!told)
                {
                    write_lifecycle_log("free-space-floor notice failed: " + told.error().message);
                }
                else if (*told)
                {
                    write_lifecycle_log("free-space-floor notice sent to the owner (" + key + ")");
                }
            }
        }
        const std::lock_guard<std::mutex> census_lock(census_state->mutex);
        if (census_state->census)
        {
            census_state->census->reclaim = std::move(listing);
        }
    }

    std::pair<Orchestrator::FreeSpaceFloorMonitor::Transition, bool> Server::run_free_space_floor_check(BuildCensusState* census_state)
    {
        std::string database_path;
        {
            const std::lock_guard<std::mutex> census_lock(census_state->mutex);
            database_path = census_state->database_path;
        }
        // Probing is two GetDiskFreeSpaceEx calls: no lock is held for it.
        const Orchestrator::FreeSpaceFloorStatus floor = Orchestrator::read_free_space_floor(database_path);
        const auto now = std::chrono::system_clock::now();
        const auto steady_now = std::chrono::steady_clock::now();
        Orchestrator::FreeSpaceFloorMonitor::Transition transition = Orchestrator::FreeSpaceFloorMonitor::Transition::None;
        ReapScheduler* trigger = nullptr;
        {
            const std::lock_guard<std::mutex> census_lock(census_state->mutex);
            transition = census_state->floor_monitor.observe(floor, now);
            const bool below = census_state->floor_monitor.below();
            const bool again = below && census_state->last_reclaim_request &&
                steady_now - *census_state->last_reclaim_request >= Orchestrator::kFolderCensusMinInterval;
            if (census_state->reclaim_trigger && (transition == Orchestrator::FreeSpaceFloorMonitor::Transition::Breached || again))
            {
                trigger = census_state->reclaim_trigger;
                census_state->last_reclaim_request = steady_now;
            }
            if (!below)
            {
                census_state->last_reclaim_request.reset();
            }
        }
        if (transition != Orchestrator::FreeSpaceFloorMonitor::Transition::None)
        {
            write_lifecycle_log("free-space-floor " + std::string(Orchestrator::free_space_floor_transition_name(transition)) + ": " +
                Orchestrator::format_free_space_floor_line(floor) +
                (transition == Orchestrator::FreeSpaceFloorMonitor::Transition::Breached
                        ? std::string(" -- new build/test jobs and worktree launches are refused; reclaim tick requested")
                        : std::string(" -- new build/test jobs and worktree launches are accepted again")));
        }
        if (trigger)
        {
            trigger->request_reclaim(); // never blocks: sets a flag and wakes the reap thread
        }
        return {transition, trigger != nullptr};
    }

    void Server::run_periodic_worktree_reap(
        std::stop_token stop_token, std::string database_path, ReapScheduler* scheduler, BuildCensusState* census_state,
        ReapRunSink* run_sink)
    {
        // progress-tripwire slot, see
        // Storage::ProgressTripwire. Its
        // cadence follows the live run interval (re-published every wake).
        Storage::ScopedProgressSlot progress_slot("worktree-reap", Orchestrator::reap_run_interval());

        // See kSessionReapFirstDelay's own
        // comment. One tick = one own DB connection (never db()/
        // dispatch_mutex_, never AgentSessionRegistry), read-only against
        // the database; only the filesystem/git side deletes anything,
        // and only when the reaper is switched on.
        bool logged_session_reap_off = false;
        // Returns what it did (summed from the
        // reports reap_terminal_session_worktrees already returns) for the
        // run log; the pass itself is unchanged.
        const auto run_session_age_reap_tick = [&]() -> ReapPassOutcome {
            ReapPassOutcome outcome;
            // Renamed-away host images beside this
            // binary (<agent host binary>[.exe].old-<digits> only -- exact name,
            // install dir only), at most kAgentHostImageSweepCap per tick. A
            // running host's image stays locked and is skipped, never an
            // error. Independent of the worktree-reap switch below (these are
            // files a deploy renamed for exactly this pass). This
            // thread holds no dispatch_mutex_ and no registry lock.
            {
                const auto sweep = Orchestrator::sweep_stale_agent_host_images(Orchestrator::agent_host_exe_path().parent_path());
                if (!sweep.removed.empty()) // a still-locked image alone is not news every tick (kaarne doctor lists it)
                {
                    std::string removed;
                    for (const auto& name : sweep.removed)
                    {
                        removed += (removed.empty() ? "" : ",") + name;
                    }
                    std::string skipped;
                    for (const auto& name : sweep.skipped)
                    {
                        skipped += (skipped.empty() ? "" : ",") + name;
                    }
                    write_lifecycle_log("agent-host-image-sweep removed=" + std::to_string(sweep.removed.size()) + " [" + removed +
                        "] skipped=" + std::to_string(sweep.skipped.size()) + " [" + skipped + "] (in use / locked)" +
                        (sweep.capped ? " -- more left for the next tick" : ""));
                }
            }
            const auto enabled = Orchestrator::resolve_session_reap_enabled();
            const auto after_hours = Orchestrator::resolve_session_reap_after_hours();
            if (!enabled.value || after_hours.hours <= 0)
            {
                if (!logged_session_reap_off)
                {
                    write_lifecycle_log(
                        std::string("session-reap: off (session_reap_enabled=") + (enabled.value ? "true" : "false") +
                        ", session_reap_after_hours=" + std::to_string(after_hours.hours) +
                        ") -- nothing reaped; `" + Brand::brand_command("--reap-worktrees --dry-run` lists what it would reap"));
                    logged_session_reap_off = true;
                }
                outcome.ran = false;
                return outcome;
            }
            logged_session_reap_off = false;

            auto db = Storage::Database::create(database_path);
            if (!db)
            {
                write_lifecycle_log("session-reap tick skipped: could not open database: " + db.error().message);
                outcome.errors.push_back("session-age: could not open database: " + db.error().message);
                return outcome;
            }
            if (auto busy_timeout = db->set_busy_timeout(5000); !busy_timeout)
            {
                write_lifecycle_log("session-reap tick skipped: busy_timeout pragma failed: " + busy_timeout.error().message);
                outcome.errors.push_back("session-age: busy_timeout pragma failed: " + busy_timeout.error().message);
                return outcome;
            }
            auto records = Orchestrator::load_session_age_records(*db);
            if (!records)
            {
                write_lifecycle_log("session-reap tick skipped: could not read agent_session rows: " + records.error().message);
                outcome.errors.push_back("session-age: could not read agent_session rows: " + records.error().message);
                return outcome;
            }
            // One pass per git repository, at its top-level (see run_sweep).
            const Orchestrator::ScopedGitLogLabel select_label("session-reap");
            const auto selection = Orchestrator::select_reap_repo_roots(Orchestrator::load_local_repo_roots(*db));
            for (const auto& skip : selection.skipped)
            {
                write_lifecycle_log("session-reap " + Orchestrator::format_reap_repo_root_skip(skip));
            }
            const std::vector<std::filesystem::path>& repo_roots = selection.roots;

            Orchestrator::SessionAgeReapOptions options;
            options.older_than_hours = static_cast<double>(after_hours.hours);
            options.dry_run = false;
            options.refresh_records = [&db]() -> std::optional<std::vector<Orchestrator::SessionAgeRecord>> {
                auto fresh = Orchestrator::load_session_age_records(*db);
                if (!fresh)
                {
                    return std::nullopt;
                }
                return std::move(*fresh);
            };
            options.should_stop = [&stop_token]() { return stop_token.stop_requested(); };
            // off unless
            // reap_unowned_enabled is set; the tick itself must be on as well.
            const auto unowned_enabled = Orchestrator::resolve_reap_unowned_enabled();
            const auto unowned_days = Orchestrator::resolve_reap_unowned_after_days();
            options.include_unowned = unowned_enabled.value;
            options.unowned_older_than_days = static_cast<double>(unowned_days.days);

            // Labelled, and one `git worktree
            // list` per REPOSITORY for this pass -- nested registrations of
            // the same repo share it (Orchestrator::ScopedWorktreeListShare).
            const Orchestrator::ScopedGitLogLabel git_label("session-reap");
            const Orchestrator::ScopedWorktreeListShare share_listings;
            for (const auto& repo_root : repo_roots)
            {
                if (stop_token.stop_requested())
                {
                    return outcome;
                }
                auto report = Orchestrator::reap_terminal_session_worktrees(repo_root, *records, options);
                if (!report)
                {
                    write_lifecycle_log("session-reap repo=" + utf8_string(repo_root) + " error=" + report.error().message);
                    outcome.errors.push_back("session-age repo " + utf8_string(repo_root) + ": " + report.error().message);
                    continue;
                }
                outcome.counts.worktrees_reaped += report->reaped;
                outcome.counts.worktrees_held += std::max(0, report->skipped - report->missing);
                outcome.counts.worktrees_young += report->young;
                outcome.counts.errors += report->failed;
                outcome.counts.bytes_freed += report->bytes_freed;
                outcome.counts.errors += report->orphans_failed;
                outcome.counts.build_dirs_reaped += report->orphans_reaped;
                for (const auto& entry : report->entries)
                {
                    if (entry.state == "reaped" && entry.build_dir_removed)
                    {
                        ++outcome.counts.build_dirs_reaped;
                    }
                }
                for (const auto& orphan : report->orphans)
                {
                    if (orphan.state != "reaped" && orphan.state != "failed")
                    {
                        continue;
                    }
                    write_lifecycle_log(
                        "session-reap orphan-build-dir " + orphan.state + " bytes_freed=" + std::to_string(orphan.bytes_freed) +
                        " build_dir=" + utf8_string(orphan.build_dir) + " reason=\"" + orphan.reason + "\"");
                }
                // One line per reap: session id(s) + bytes freed.
                for (const auto& entry : report->entries)
                {
                    if (entry.state != "reaped" && entry.state != "failed")
                    {
                        continue;
                    }
                    std::string sessions;
                    for (const auto& id : entry.session_ids)
                    {
                        sessions += (sessions.empty() ? "" : ",") + id;
                    }
                    write_lifecycle_log(
                        "session-reap " + entry.state + " sessions=" + sessions + " bytes_freed=" + std::to_string(entry.bytes_freed) +
                        " worktree=" + utf8_string(entry.worktree_path) + " branch=" + entry.branch +
                        " branch_kept=" + (entry.branch_preserved ? "true" : "false") +
                        " build_dir_removed=" + (entry.build_dir_removed ? "true" : "false") + " reason=\"" + entry.reason + "\"");
                }
                write_lifecycle_log(
                    "session-reap repo=" + utf8_string(repo_root) + " older_than_hours=" + std::to_string(after_hours.hours) +
                    " worktrees=" + std::to_string(report->entries.size()) + " live=" + std::to_string(report->live) +
                    " young=" + std::to_string(report->young) + " skipped=" + std::to_string(report->skipped) +
                    " reaped=" + std::to_string(report->reaped) + " failed=" + std::to_string(report->failed) +
                    " bytes_freed=" + std::to_string(report->bytes_freed) +
                    (report->include_unowned ? " unowned=" + std::to_string(report->unowned) +
                            " orphan_build_dirs_reaped=" + std::to_string(report->orphans_reaped) +
                            " unowned_older_than_days=" + std::to_string(unowned_days.days)
                                             : std::string()));
            }
            return outcome;
        };

        // The quick-chat scratch dir sweep (startup pass at the same first
        // delay as the session-age tick, then every `interval`). Same shape
        // as the tick above: one own DB connection, read-only rows, never
        // db()/dispatch_mutex_, never AgentSessionRegistry, no writer job;
        // only the filesystem side deletes, and only when
        // the unattended reapers are turned on (session_reap_enabled) and the knob
        // quick_chat_scratch_reap_days is > 0.
        bool logged_quick_chat_sweep_off = false;
        const auto run_quick_chat_scratch_tick = [&]() -> ReapPassOutcome { // + its counts
            ReapPassOutcome outcome;
            const auto enabled = Orchestrator::resolve_session_reap_enabled();
            const auto days = Orchestrator::resolve_quick_chat_scratch_reap_days();
            if (!enabled.value || days.days <= 0)
            {
                if (!logged_quick_chat_sweep_off)
                {
                    write_lifecycle_log(
                        std::string("quick-chat-scratch: off (session_reap_enabled=") + (enabled.value ? "true" : "false") +
                        ", quick_chat_scratch_reap_days=" + std::to_string(days.days) +
                        ") -- nothing reaped; `" + Brand::brand_command("--reap-quick-chat --dry-run` lists what it would reap"));
                    logged_quick_chat_sweep_off = true;
                }
                outcome.ran = false;
                return outcome;
            }
            logged_quick_chat_sweep_off = false;

            auto db = Storage::Database::create(database_path);
            if (!db)
            {
                write_lifecycle_log("quick-chat-scratch tick skipped: could not open database: " + db.error().message);
                outcome.errors.push_back("quick-chat: could not open database: " + db.error().message);
                return outcome;
            }
            if (auto busy_timeout = db->set_busy_timeout(5000); !busy_timeout)
            {
                write_lifecycle_log("quick-chat-scratch tick skipped: busy_timeout pragma failed: " + busy_timeout.error().message);
                outcome.errors.push_back("quick-chat: busy_timeout pragma failed: " + busy_timeout.error().message);
                return outcome;
            }
            auto records = Orchestrator::load_session_age_records(*db);
            if (!records)
            {
                write_lifecycle_log("quick-chat-scratch tick skipped: could not read agent_session rows: " + records.error().message);
                outcome.errors.push_back("quick-chat: could not read agent_session rows: " + records.error().message);
                return outcome;
            }

            Orchestrator::QuickChatScratchSweepOptions options;
            options.older_than_days = static_cast<double>(days.days);
            options.dry_run = false;
            options.profile_dir = Orchestrator::quick_chat_sweep_profile_dir();
            options.refresh_records = [&db]() -> std::optional<std::vector<Orchestrator::SessionAgeRecord>> {
                auto fresh = Orchestrator::load_session_age_records(*db);
                if (!fresh)
                {
                    return std::nullopt;
                }
                return std::move(*fresh);
            };
            options.should_stop = [&stop_token]() { return stop_token.stop_requested(); };

            const auto root = Orchestrator::central_quick_chat_root();
            auto report = Orchestrator::sweep_quick_chat_scratch(root, *records, options);
            if (!report)
            {
                write_lifecycle_log("quick-chat-scratch root=" + utf8_string(root) + " error=" + report.error().message);
                outcome.errors.push_back("quick-chat " + utf8_string(root) + ": " + report.error().message);
                return outcome;
            }
            outcome.counts.scratch_dirs_reaped += report->reaped;
            outcome.counts.errors += report->failed;
            for (const auto& entry : report->entries)
            {
                if (entry.state != "reaped" && entry.state != "failed")
                {
                    continue;
                }
                std::string sessions;
                for (const auto& id : entry.session_ids)
                {
                    sessions += (sessions.empty() ? "" : ",") + id;
                }
                write_lifecycle_log(
                    std::string("cleanup-worktree ") + entry.state + " session=" + (sessions.empty() ? "none" : sessions) +
                    " reason=quick-chat-scratch age_days=" + std::to_string(entry.age_days) + " path=" + utf8_string(entry.path));
            }
            write_lifecycle_log(
                "quick-chat-scratch root=" + utf8_string(root) + " older_than_days=" + std::to_string(days.days) +
                " dirs=" + std::to_string(report->entries.size()) + " live=" + std::to_string(report->live) +
                " young=" + std::to_string(report->young) + " skipped=" + std::to_string(report->skipped) +
                " reaped=" + std::to_string(report->reaped) + " failed=" + std::to_string(report->failed));
            return outcome;
        };

        // The three cadences (sweep, session-
        // age, quick-chat) used to be three local deadlines off a fixed
        // `interval`; ReapScheduler now owns them and re-reads the run
        // interval before every wait (a dashboard save re-arms at once).
        // Same order of passes per wake as before: quick-chat, session-age,
        // then the sweep.
        // The sweep pass, lifted out of the loop
        // body into a lambda (same code, same order) so every wake can go
        // through run_recorded_reap_wake, which records the run.
        const auto run_sweep = [&]() -> ReapPassOutcome {
            ReapPassOutcome outcome;
            // build_reap_after_hours, read live per sweep:
            // the idle-age floor for the two automatic build
            // deletions below.
            const double build_min_idle_hours = static_cast<double>(Orchestrator::resolve_build_reap_after_hours().hours);

            auto db = Storage::Database::create(database_path);
            if (!db)
            {
                write_lifecycle_log("worktree-reap tick skipped: could not open database: " + db.error().message);
                outcome.errors.push_back("sweep: could not open database: " + db.error().message);
                return outcome;
            }
            // Same "own PRAGMA busy_timeout, own connection, never db()/
            // dispatch_mutex_" pattern as ingest_db_/PeriodicBackup.cpp's
            // own online_backup — a slow reap pass (a full disk walk per
            // worktree) must never stall an in-flight request.
            if (auto busy_timeout = db->set_busy_timeout(5000); !busy_timeout)
            {
                write_lifecycle_log("worktree-reap tick skipped: busy_timeout pragma failed: " + busy_timeout.error().message);
                outcome.errors.push_back("sweep: busy_timeout pragma failed: " + busy_timeout.error().message);
                return outcome;
            }

            // Every repo THIS machine has a local checkout
            // for (Storage::repo_local_root's own "where this repo lives
            // on THIS machine" column) — across every workspace, plus the
            // unassigned bucket (Storage::list_repos' own
            // `workspace_id=nullopt` meaning) — gets its own worktree-
            // root slot under Orchestrator::central_worktrees_root(), so
            // this daily pass sweeps all of them, not one hardcoded repo.
            // A repo with no local_root at all has nothing under that
            // root to sweep and is simply skipped, never resolved to a
            // bogus path.
            //
            // The registered roots
            // (Orchestrator::load_local_repo_roots, the session-age pass's
            // own list) reduced to one per git repository at its top-level;
            // an indexed module repo (src/kaarne, mcp, ...) or a folder
            // inside another repo is logged and skipped, never swept under
            // its own leaf name. Labelled like the passes below.
            const Orchestrator::ScopedGitLogLabel git_label("worktree-reap");
            const auto selection = Orchestrator::select_reap_repo_roots(Orchestrator::load_local_repo_roots(*db));
            for (const auto& skip : selection.skipped)
            {
                write_lifecycle_log("worktree-reap " + Orchestrator::format_reap_repo_root_skip(skip));
            }
            const std::vector<std::filesystem::path>& repo_roots = selection.roots;

            if (repo_roots.empty())
            {
                write_lifecycle_log("worktree-reap tick: no repo with a local_root on this machine -- nothing to sweep");
                return outcome;
            }

            // One session snapshot, shared across every repo swept this
            // tick — Orchestrator::build_session_lookup's own join logic
            // (Worktree.cpp), the SAME code AdminCli.cpp's own
            // `--reap-worktrees` uses, so the two can never disagree on
            // "does this worktree belong to a session."
            auto session_rows =
                Storage::list_agent_sessions_for_workspaces(*db, std::nullopt, Storage::AgentSessionFilter{.include_quick = true});
            const std::string snapshot_at = Platform::utc_iso8601_now(); // Logged on every per-repo summary line
            std::vector<Orchestrator::ReapSessionRecord> records;
            if (session_rows)
            {
                records.reserve(session_rows->size());
                for (auto& row : *session_rows)
                {
                    records.push_back(Orchestrator::ReapSessionRecord{
                        .session_id = row.session_id, .status = row.status, .working_dir = row.working_dir});
                }
            }
            // The
            // build-budget eviction below needs this same records
            // snapshot too, so `records` is copied into build_session_
            // lookup here (never moved) rather than consumed by it —
            // reap_worktrees' own per-repo sweep and the build-budget
            // pass right after it share one DB read, one snapshot, per
            // tick.
            const Orchestrator::ReapSessionLookup session_lookup = Orchestrator::build_session_lookup(records);

            // The snapshot
            // above is minutes old by the time a later repo pass reaches a
            // worktree (one Kaarne pass took ~9.5 min, and a
            // worktree launched inside it lost its checkout). reap_worktrees no
            // longer removes any checkout; before each build-dir delete it
            // re-reads the rows on this tick's own connection and applies the
            // STALE rule with session_reap_after_hours (24 when that is 0 --
            // the sweep runs even with the session-age pass off).
            Orchestrator::SweepLiveGuard live_guard;
            {
                const int hold_hours = Orchestrator::resolve_session_reap_after_hours().hours;
                live_guard.hold_hours =
                    static_cast<double>(hold_hours > 0 ? hold_hours : Orchestrator::kDefaultSessionReapAfterHours);
            }
            live_guard.refresh_records = [&db]() -> std::optional<std::vector<Orchestrator::SessionAgeRecord>> {
                auto fresh = Orchestrator::load_session_age_records(*db);
                if (!fresh)
                {
                    return std::nullopt;
                }
                return std::move(*fresh);
            };

            // Labelled (git_label above), one listing per repository (see the session-age pass).
            const Orchestrator::ScopedWorktreeListShare share_listings;
            for (const auto& repo_root : repo_roots)
            {
                // REAL PASS (dry_run=false) — the very FIRST one is
                // gated against live data by an in-session
                // confirmation (AdminCli's `--reap-worktrees --dry-run` first);
                // once that has happened, this tick runs the ordinary,
                // unattended daily pass.
                auto report = Orchestrator::reap_worktrees(
                    repo_root, session_lookup, /*dry_run=*/false, /*include_non_canonical=*/false, build_min_idle_hours, live_guard);
                if (!report)
                {
                    write_lifecycle_log("worktree-reap repo=" + utf8_string(repo_root) + " error=" + report.error().message);
                    outcome.errors.push_back("sweep repo " + utf8_string(repo_root) + ": " + report.error().message);
                    continue;
                }
                outcome.counts.worktrees_reaped += report->worktrees_removed;
                outcome.counts.build_dirs_reaped += report->build_dirs_deleted;
                outcome.counts.bytes_freed += report->build_bytes_freed + report->checkout_bytes_freed;
                // One line per entry that deleted (or failed to delete) something, then the summary.
                for (const auto& line : Orchestrator::format_reap_sweep_log_lines(repo_root, *report, snapshot_at))
                {
                    write_lifecycle_log(line);
                }
            }

            // The build-root disk BUDGET's own daily pass,
            // independent of the per-repo sweep above (see Worktree.hpp's
            // own "build-root disk BUDGET" section header comment
            // for how the two censuses differ). Orchestrator::
            // run_build_budget_tick owns the manual/auto mode dispatch
            // itself (manual: `ran=false`, nothing computed or deleted —
            // the board/CLI compute their own census on demand instead;
            // auto: evicts LRU-oldest eligible candidates until back at
            // or under budget) — this call site only ever logs what that
            // function already did, one line per deletion (path, kind,
            // size, deleted, bytes freed, used before/after, budget).
            const auto build_reap_mode = Orchestrator::resolve_build_reap_mode();
            const auto build_budget = Orchestrator::resolve_build_budget_bytes();
            // Read build_census_thread_'s own
            // persisted census (a mutex-lock-and-copy, no filesystem IO)
            // instead of letting run_build_budget_tick walk build_root()
            // itself; nullopt falls back to that old live-walk behavior
            // (this function's own Worktree.hpp comment), which is all
            // that ever happens before the census thread's first tick.
            std::optional<Orchestrator::PersistedBuildCensus> persisted_census;
            {
                const std::lock_guard<std::mutex> census_lock(census_state->mutex);
                persisted_census = census_state->census;
            }

            // The census line, visible before
            // it bites: one summary line per worktree-reap tick (this
            // function's own kWorktreeReapInterval cadence), total bytes
            // + count across every build dir the persisted census last
            // saw — whatever the refresher thread has produced so far
            // (nullopt/empty before its own first tick, same "honest, not
            // fabricated" stance every other persisted-census reader
            // already takes).
            {
                std::uint64_t total_bytes = 0;
                std::size_t entry_count = 0;
                if (persisted_census)
                {
                    entry_count = persisted_census->entries.size();
                    for (const auto& entry : persisted_census->entries)
                    {
                        total_bytes += entry.bytes;
                    }
                }
                write_lifecycle_log(
                    "build-census: " + std::to_string(entry_count) + " build dir(s), " + std::to_string(total_bytes)
                    + " bytes total");
            }

            const auto tick_result =
                Orchestrator::run_build_budget_tick(
                    build_reap_mode.mode, build_budget.bytes, records, persisted_census, build_min_idle_hours);
            if (tick_result.ran)
            {
                std::uint64_t used_bytes = tick_result.plan.used_bytes;
                for (std::size_t i = 0; i < tick_result.plan.to_evict.size(); ++i)
                {
                    const auto& candidate = tick_result.plan.to_evict[i];
                    const auto& evicted = tick_result.outcomes[i];
                    const std::uint64_t used_before = used_bytes;
                    if (evicted.deleted)
                    {
                        used_bytes -= std::min(used_bytes, evicted.bytes_freed);
                        ++outcome.counts.build_dirs_reaped;
                        outcome.counts.bytes_freed += evicted.bytes_freed;
                    }
                    else
                    {
                        ++outcome.counts.build_dirs_skipped;
                    }
                    write_lifecycle_log(
                        "build-budget-reap auto path=" + utf8_string(candidate.path)
                        + " kind=" + Orchestrator::build_dir_kind_label(candidate.kind)
                        + " size_bytes=" + std::to_string(candidate.size_bytes) + " deleted=" + (evicted.deleted ? "true" : "false")
                        + " bytes_freed=" + std::to_string(evicted.bytes_freed) + " used_before=" + std::to_string(used_before)
                        + " used_after=" + std::to_string(used_bytes) + " budget_bytes=" + std::to_string(build_budget.bytes)
                        + " reason=\"" + evicted.reason + "\"");
                }
            }

            // The reclaim decision for EVERY folder of
            // the persisted folder census, listed to this log and to census.json (`reclaim`) on every
            // tick, whatever the switches say (all off by default: nothing is reclaimed then).
            run_reclaim_listing_tick(*db, census_state, [&stop_token] { return stop_token.stop_requested(); });
            return outcome;
        };

        // Boot: a run the previous daemon left 'running' is closed 'interrupted'.
        // No sink (never in production -- Server::create always passes one):
        // the passes still run, nothing is recorded.
        struct NoRecordSink final : ReapRunSink
        {
            std::optional<std::int64_t> begin(std::string_view, std::string_view, const Storage::ReapRunSettings&) override
            {
                return std::nullopt;
            }
            void finish(std::int64_t, std::string_view, const Storage::ReapRunCounts&, std::int64_t, std::string_view) override {}
            void recover_interrupted() override {}
        } no_record;
        if (run_sink)
        {
            run_sink->recover_interrupted();
        }

        ReapScheduler::Clock::duration logged_interval{};
        while (true)
        {
            const std::optional<ReapScheduler::Due> due = scheduler->wait_next(stop_token);
            if (!due || stop_token.stop_requested())
            {
                return;
            }
            // A reclaim tick the free-space floor asked for. The sweep below runs one
            // anyway when it is due; otherwise it runs here on its own connection, outside the recorded wake.
            if (due->reclaim && !due->sweep)
            {
                auto db = Storage::Database::create(database_path);
                if (!db)
                {
                    write_lifecycle_log("reclaim tick (free-space floor) skipped: could not open database: " + db.error().message);
                }
                else if (auto busy_timeout = db->set_busy_timeout(5000); !busy_timeout)
                {
                    write_lifecycle_log(
                        "reclaim tick (free-space floor) skipped: busy_timeout pragma failed: " + busy_timeout.error().message);
                }
                else
                {
                    write_lifecycle_log("reclaim tick (free-space floor): requested by a breach");
                    run_reclaim_listing_tick(*db, census_state, [&stop_token] { return stop_token.stop_requested(); });
                }
                if (stop_token.stop_requested())
                {
                    return;
                }
                if (!due->session_age && !due->quick_chat)
                {
                    continue;
                }
            }
            const auto armed_interval = scheduler->current_interval();
            progress_slot.set_cadence(std::chrono::duration_cast<std::chrono::milliseconds>(armed_interval));
            progress_slot.tick();
            if (armed_interval != logged_interval)
            {
                write_lifecycle_log(
                    "worktree-reap: run interval " +
                    std::to_string(std::chrono::duration_cast<std::chrono::seconds>(armed_interval).count()) +
                    " s (reap_run_interval_hours), worktree_reap_after_hours=" +
                    std::to_string(Orchestrator::resolve_session_reap_after_hours().hours) +
                    ", build_reap_after_hours=" + std::to_string(Orchestrator::resolve_build_reap_after_hours().hours));
                logged_interval = armed_interval;
            }

            // The same passes in the same order,
            // now through the recorder -- START record, the passes, END record
            // with their counts. The settings in force are snapshotted here.
            const auto session_enabled = Orchestrator::resolve_session_reap_enabled();
            const auto worktree_hours = Orchestrator::resolve_session_reap_after_hours();
            ReapRunContext context;
            context.settings.worktree_after_hours = worktree_hours.hours;
            context.settings.build_after_hours = Orchestrator::resolve_build_reap_after_hours().hours;
            context.settings.interval_hours = std::chrono::duration<double, std::ratio<3600>>(armed_interval).count();
            context.session_age_on = session_enabled.value && worktree_hours.hours > 0;
            context.quick_chat_on = session_enabled.value && Orchestrator::resolve_quick_chat_scratch_reap_days().days > 0;
            // This wake's git cost for GET
            // /api/status (`backgroundGit.worktreeReap`).
            worktree_reap_interval_seconds_seen().store(std::chrono::duration_cast<std::chrono::seconds>(armed_interval).count());
            const auto wake_started = std::chrono::steady_clock::now();
            const std::uint64_t wake_spawns_before = Orchestrator::git_spawns_on_this_thread();
            const ReapWakeResult wake = run_recorded_reap_wake(
                *due, ReapPassRunners{.quick_chat = run_quick_chat_scratch_tick, .session_age = run_session_age_reap_tick, .sweep = run_sweep},
                context, run_sink ? *run_sink : no_record, [&stop_token] { return stop_token.stop_requested(); });
            {
                const std::uint64_t wake_spawns = Orchestrator::git_spawns_on_this_thread() - wake_spawns_before;
                const std::lock_guard lock(background_git_status_mutex());
                auto& record = worktree_reap_record();
                record.last_run_at = to_iso_utc_seconds(std::chrono::system_clock::now());
                record.last_duration_ms =
                    std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - wake_started).count();
                record.last_spawns = wake_spawns;
                record.last_result = wake.kind + " " + wake.status;
                ++record.runs;
                record.total_spawns += wake_spawns;
            }
            if (wake.run_id)
            {
                write_lifecycle_log(
                    "reap-run " + std::to_string(*wake.run_id) + " " + wake.kind + " status=" + wake.status +
                    " worktrees_reaped=" + std::to_string(wake.counts.worktrees_reaped) +
                    " build_dirs_reaped=" + std::to_string(wake.counts.build_dirs_reaped) +
                    " held=" + std::to_string(wake.counts.worktrees_held) + " errors=" + std::to_string(wake.counts.errors));
            }
            if (wake.stopped || stop_token.stop_requested())
            {
                return;
            }
        }
    }

    // build_census_
    // thread_'s own body. See this method's own Server.hpp declaration
    // comment for the lifetime/no-`this`/no-DB reasoning.
    void Server::run_periodic_build_census_refresh(std::stop_token stop_token, BuildCensusState* state)
    {
        // This thread's own progress-
        // tripwire slot — ticked every time the sleep below wakes (skipped
        // ticks included), cadence re-published every iteration alongside
        // the re-resolved interval. See Storage::ProgressTripwire.
        Storage::ScopedProgressSlot progress_slot(
            "build-census-refresh", std::chrono::seconds{std::max(0, Orchestrator::resolve_census_interval_seconds().seconds)});
        while (true)
        {
            // Re-resolved every loop iteration (never cached once at
            // thread start) so a live `--set-census-interval`/config.json
            // edit takes effect from the NEXT sleep cycle, no daemon
            // restart needed.
            const auto interval_setting = Orchestrator::resolve_census_interval_seconds();
            const std::chrono::seconds interval{std::max(0, interval_setting.seconds)};
            progress_slot.set_cadence(interval);

            std::mutex wait_mutex;
            std::condition_variable_any wait_cv;
            std::unique_lock lock(wait_mutex);
            wait_cv.wait_for(lock, stop_token, interval, [] { return false; });
            lock.unlock();

            if (stop_token.stop_requested())
            {
                return;
            }
            progress_slot.tick();

            // The free-space floor, every tick -- also while the census pauses for a
            // gate, since a gate run is exactly what fills the disk. Two probes, no walk, no database.
            (void)run_free_space_floor_check(state);

            const auto pause_setting = Orchestrator::resolve_census_pause_during_gate();
            if (pause_setting.value && Orchestrator::census_gate_lock_present())
            {
                // Paused entirely -- neither the in-memory copy nor
                // census.json changes this tick, so `at` simply gets
                // staler until the gate lifts (censusStale on the route
                // discloses this, never silently hidden).
                write_lifecycle_log("census-refresh tick skipped: build_root()/.gate-lock present, census_pause_during_gate=true");
                continue;
            }

            std::optional<Orchestrator::PersistedBuildCensus> previous;
            {
                const std::lock_guard<std::mutex> state_lock(state->mutex);
                previous = state->census;
            }

            Orchestrator::PersistedBuildCensus fresh = Orchestrator::refresh_build_census(previous, interval);

            // The folder census of
            // every root, at most every kFolderCensusMinInterval; carried
            // forward (with its own `at`) in between. Read-only walk.
            fresh.folders = previous ? previous->folders : nullptr;
            const auto now = std::chrono::system_clock::now();
            if (!fresh.folders || !fresh.folders->at || now - *fresh.folders->at >= Orchestrator::kFolderCensusMinInterval)
            {
                progress_slot.tick(); // the build census above was one walk; this is a second, longer one
                auto folders = std::make_shared<Orchestrator::FolderCensus>(Orchestrator::run_folder_census(
                    Orchestrator::resolve_folder_census_roots(state->database_path), now, [&stop_token] { return stop_token.stop_requested(); }));
                if (folders->stopped)
                {
                    write_lifecycle_log("folder-census: stopped part-way (daemon stopping) -- the previous folder census is kept");
                    return; // the thread is ending; a partial census is never persisted
                }
                std::uint64_t walk_errors = 0;
                for (const auto& root : folders->roots)
                {
                    walk_errors += root.walk_errors;
                }
                write_lifecycle_log("folder-census: " + std::to_string(folders->entries.size()) + " entries, " +
                    std::to_string(folders->total.bytes) + " bytes over " + std::to_string(folders->roots.size()) + " roots in " +
                    std::to_string(folders->duration.count()) + " ms, walk_errors=" + std::to_string(walk_errors));
                fresh.folders = std::move(folders);
                progress_slot.tick();
            }

            // The reclaim listing is the reap thread's; carry the newest one
            // (it may have been set while this tick walked) into what is written and stored.
            {
                const std::lock_guard<std::mutex> state_lock(state->mutex);
                if (state->census && state->census->reclaim)
                {
                    fresh.reclaim = state->census->reclaim;
                }
            }

            if (auto written = Orchestrator::write_build_census_json(fresh); !written)
            {
                write_lifecycle_log("census-refresh tick: failed to persist census.json: " + written.error().message);
                // Still update the in-memory copy below even though the
                // disk write failed -- the route/reap tick can still use
                // it this tick, just without the durability-across-
                // restart guarantee; one bad write must not also throw
                // away a perfectly good fresh walk.
            }

            {
                const std::lock_guard<std::mutex> state_lock(state->mutex);
                if (state->census && state->census->reclaim)
                {
                    fresh.reclaim = state->census->reclaim; // a listing set during the write above is never lost
                }
                state->census = fresh;
            }
        }
    }

    namespace
    {
        // per-category state the watchdog keeps across its own
        // ticks — one instance each for dispatch_mutex_, the write-queue's
        // current job, and http-pool saturation. `episode_since` identifies
        // WHICH stuck episode is being tracked (compared against the
        // publisher's own `since` for dispatch/write-queue, or set to the
        // tick that first observed saturation for http-pool, which has no
        // publisher-owned `since` of its own) — a new episode resets
        // `last_logged_at` (so a genuinely NEW hold gets its own line
        // immediately, not silently absorbed into the previous episode's
        // 60s rate limit) and `dumped_this_episode`.
        struct WatchdogCategoryState
        {
            std::optional<std::chrono::steady_clock::time_point> episode_since;
            std::optional<std::chrono::steady_clock::time_point> last_logged_at;
            bool dumped_this_episode = false;
        };

        [[nodiscard]] std::string thread_id_to_string(std::thread::id tid)
        {
            std::ostringstream stream;
            stream << tid;
            return stream.str();
        }
    } // namespace

    // See this method's own Server.hpp
    // declaration comment for the lifetime/no-`this`/declared-last
    // reasoning. Three independent checks per tick, each with its own
    // WatchdogCategoryState so one being mid-episode never affects the
    // others' own rate limiting:
    //
    //   (1) dispatch_mutex_ — dispatch_holder->snapshot(). A hold past
    //       threshold logs `dispatch_mutex STILL-HELD label=… heldMs=…
    //       tid=… pid=…` (rate-limited to once per 60s while the SAME
    //       episode — same `since` — stays held) and, on that episode's
    //       FIRST crossing only, writes one minidump under this process's
    //       OWN cwd-relative .kaarne (a sidecar's dump
    //       belongs to ITS OWN worktree, not the daemon's root — unlike
    //       append_lock_trace_log's shared-log routing, deliberately NOT
    //       reused here).
    //   (2) The write-queue's current job — write_queue->current_job_
    //       snapshot(). Past threshold logs `write-queue STILL-RUNNING
    //       label=… runningMs=…`, same per-episode rate limit, no dump
    //       (a wedged single SQLite statement is not a whole-process
    //       hang the way a permanently-unreleased dispatch_mutex_ is).
    //   (3) HTTP worker saturation — http_in_flight vs. Storage::
    //       http_thread_pool_total(), dashboard/HTTP process only
    //       (is_dashboard_process — a stdio sidecar has no httplib::Server
    //       to saturate). Sustained (not momentary) saturation past
    //       threshold logs `http-pool STILL-SATURATED busy=N/total=M`,
    //       same rate limit, no dump.
    //
    //   (4) — slow-io spans:
    //       Storage::slow_io_spans().snapshot(), i.e. every in-flight
    //       UnlockForSlowIo window and every blocking AgentProcess::wait,
    //       across ALL threads. A past silent hang was invisible
    //       to (1)-(3): a thread wedged in the deliberately-unlocked
    //       /api/worktrees git sweep holds no dispatch_mutex_, runs no
    //       writer job and occupies one http worker. A span running past
    //       budget + threshold logs `slow-io STILL-RUNNING label=… site=…
    //       runningMs=… budgetMs=… tid=… pid=… overdue=N`, rate-limited
    //       to once per 60s PER SPAN (a new span gets its own line at
    //       once), at most kMaxSlowIoLinesPerTick per tick oldest first;
    //       ONE minidump per contiguous episode in which some span is
    //       past budget + Storage::hang_watchdog_escalate_ms() (10x
    //       threshold — a slow-io span is allowed to be slow).
    //   (5) — the progress tripwire:
    //       Storage::progress_tripwire().snapshot(). A periodic thread
    //       whose last tick is older than max(3 x cadence, threshold)
    //       logs `periodic STALLED name=… ageMs=… cadenceMs=… limitMs=…
    //       pid=…` (60s rate limit per slot per episode — episode = that
    //       slot's last-tick value), one minidump per slot episode past
    //       max(limit, escalate), and — ONLY when
    //       Orchestrator::resolve_hang_exit_after_seconds() is enabled
    //       (default 0 = off), once the stall also exceeds that many seconds — one
    //       `hang-exit requested` line plus Storage::invoke_hang_stop_
    //       handler("hang") (main.cpp's request_daemon_stop in the http
    //       daemon), at most once per watchdog lifetime.
    //
    // NEVER takes dispatch_mutex_ (or write_queue_'s own internal mutex_,
    // or anything else this process's real work holds) — every read above
    // goes through a dedicated ActivityMarker/atomic/registry whose own
    // lock is only ever held for a copy, by construction (see
    // ActivityMarker's, SlowIoSpans's and ProgressTripwire's own
    // LockTrace.hpp comments). A watchdog that can block on the very thing
    // it watches for is not a watchdog.
    void Server::run_hang_watchdog(
        std::stop_token stop_token, Storage::ActivityMarker* dispatch_holder, Storage::WriteQueue* write_queue,
        std::atomic<int>* http_in_flight, bool is_dashboard_process)
    {
        run_hang_watchdog_with_commit(std::move(stop_token), dispatch_holder, write_queue, http_in_flight, is_dashboard_process, nullptr);
    }

    void Server::run_hang_watchdog_with_commit(
        std::stop_token stop_token, Storage::ActivityMarker* dispatch_holder, Storage::WriteQueue* write_queue,
        std::atomic<int>* http_in_flight, bool is_dashboard_process, std::shared_ptr<CommitWatchdog> commit_watchdog)
    {
        std::mutex wait_mutex;
        std::condition_variable_any wait_cv;
        constexpr std::chrono::seconds kLogRepeatInterval{60};

        // Who writes the dump -- the daemon, or a stdio kaarne.exe (then with the
        // agent session it belongs to) -- and which build. Goes into the dump's file name and its log line.
        const auto dump_identity = [is_dashboard_process]() {
            Storage::DumpIdentity identity;
            identity.role = is_dashboard_process ? Storage::DumpRole::daemon : Storage::DumpRole::stdio;
            const BuildInfo& build = build_info();
            identity.build_id = std::string(build.commit) + (build.dirty ? "+dirty" : "");
            if (!is_dashboard_process)
            {
                if (const auto session = brand_env("AGENT_SESSION_ID"))
                {
                    identity.parent_session_id = *session;
                }
            }
            return identity;
        };

        // LOCK/LIFECYCLE RULE: with default settings nothing on this watchdog
        // thread calls an API that suspends other threads of the process or
        // waits without a bound. MiniDumpWriteDump on the own process (behind
        // write_hang_minidump) suspends every other thread and has no bound: if
        // a suspended thread holds a lock the dumper needs, the process never
        // runs again. So the hang-*.dmp is opt-in only
        // (KAARNE_FREEZE_TRAP_MINIDUMP=1, the same switch as the freeze trap's
        // P3). Every STILL-* / STALLED line and the health entries stay.
        const auto write_hang_dump_if_opted_in = [&dump_identity]() -> std::optional<Storage::MinidumpResult> {
            if (!FreezeTrap::minidump_opted_in())
            {
                return std::nullopt;
            }
            return Storage::write_hang_minidump(log_kaarne_dir_now(), dump_identity());
        };

        WatchdogCategoryState dispatch_state;
        WatchdogCategoryState writer_state;
        WatchdogCategoryState http_state;

        // (4) slow-io: per-span last-logged time (pruned every tick to the
        // spans still overdue), plus one category-wide dump flag.
        constexpr std::size_t kMaxSlowIoLinesPerTick = 8;
        std::map<std::uint64_t, std::chrono::steady_clock::time_point> slow_io_last_logged;
        bool slow_io_dumped_this_episode = false;

        // (5) tripwire: per-slot state keyed by the slot's own identity
        // (its address, stable for its registration; pruned every tick).
        struct TripwireSlotState
        {
            std::optional<std::chrono::steady_clock::time_point> episode_tick;
            std::optional<std::chrono::steady_clock::time_point> last_logged_at;
            bool dumped_this_episode = false;
            std::string dump_path; // The dump this episode wrote, for the health flag
        };
        std::map<const void*, TripwireSlotState> tripwire_states;
        bool hang_exit_requested = false;

        // The slow-io category's dump path
        // for the current episode (the dump is category-wide), kept so the
        // health flag can name it; plus the lead-without-successor check's
        // shared state and its own cadence (the first check is one interval
        // after start, so a freshly started watchdog adds nothing to the
        // write queue in its first seconds).
        std::string slow_io_dump_path;
        const auto lead_state = std::make_shared<LeadStallCheckState>();
        auto lead_last_check = std::chrono::steady_clock::now();

        while (true)
        {
            std::unique_lock lock(wait_mutex);
            wait_cv.wait_for(lock, stop_token, std::chrono::milliseconds(Storage::hang_watchdog_sample_ms()), [] { return false; });
            lock.unlock();

            if (stop_token.stop_requested())
            {
                // A stopped watchdog reports nothing: stale flags from a
                // watchdog that no longer watches would be a lie.
                lead_state->stopped.store(true);
                Storage::hang_health().set_stalls({});
                Storage::hang_health().set_leads({});
                return;
            }

            // Test seam — see Storage::hang_watchdog_sample_
            // count_for_test's own LockTrace.hpp comment: a cheap atomic
            // increment every tick, in every binary, read only by tests.
            Storage::increment_hang_watchdog_sample_count_for_test();
            FreezeSignals::hang_watchdog_tick(); // The old watchdog's own liveness

            // Test seam — see Storage::set_slow_hang_watchdog_
            // sample_for_test's own LockTrace.hpp comment: widens the
            // window between "woke up" and "actually touches
            // dispatch_holder/write_queue/http_in_flight below" so a 20x
            // destroy-mid-sample test can reliably land inside it. Off
            // (false) in every non-test binary. The window
            // ends early on stop (same cv wait as the tick above), and the
            // sample below still runs after it -- so a destroy landing
            // here still sees this thread dereference dispatch_holder/
            // write_queue/http_in_flight once ~Server() asks it to stop,
            // without every iteration paying the full 300ms.
            if (Storage::slow_hang_watchdog_sample_for_test())
            {
                std::unique_lock slow_lock(wait_mutex);
                wait_cv.wait_for(slow_lock, stop_token, std::chrono::milliseconds(300), [] { return false; });
            }

            const auto now = std::chrono::steady_clock::now();
            const long long threshold_ms = Storage::hang_watchdog_threshold_ms();

            // Commit watchdog: on this same sampling thread, no lock of the daemon's real work. Over 90 %
            // of the machine's commit limit it writes one line a minute naming the three largest processes and their owner.
            // A throw here never ends the watchdog the freeze diagnosis depends on.
            if (commit_watchdog)
            {
                try
                {
                    (void)commit_watchdog->tick(now, std::chrono::system_clock::now());
                }
                catch (...)
                {
                }
            }

            if (auto info = dispatch_holder->snapshot())
            {
                const long long held_ms = std::chrono::duration_cast<std::chrono::milliseconds>(now - info->since).count();
                if (held_ms > threshold_ms)
                {
                    if (!dispatch_state.episode_since || *dispatch_state.episode_since != info->since)
                    {
                        dispatch_state.episode_since = info->since;
                        dispatch_state.last_logged_at.reset();
                        dispatch_state.dumped_this_episode = false;
                    }
                    if (!dispatch_state.last_logged_at || now - *dispatch_state.last_logged_at >= kLogRepeatInterval)
                    {
                        Storage::append_lock_trace_log(
                            "dispatch_mutex STILL-HELD label=\"" + info->label + "\" heldMs=" + std::to_string(held_ms)
                            + " tid=" + thread_id_to_string(info->tid) + " pid=" + std::to_string(Storage::current_process_id()));
                        dispatch_state.last_logged_at = now;
                    }
                    if (!dispatch_state.dumped_this_episode)
                    {
                        // Set before the write itself -- a dump that fails
                        // (or the process this diagnoses is too wedged to
                        // finish it) must not retry every tick for the
                        // rest of this same episode; the STILL-HELD line
                        // above keeps firing every 60s regardless.
                        dispatch_state.dumped_this_episode = true;
                        if (auto dump = write_hang_dump_if_opted_in())
                        {
                            Storage::append_lock_trace_log(
                                "dispatch_mutex hang-dump path=\"" + utf8_string(dump->path) + "\" bytes="
                                + std::to_string(dump->size_bytes) + Storage::describe_dump_identity(*dump));
                        }
                    }
                }
                else
                {
                    dispatch_state.episode_since.reset();
                }
            }
            else
            {
                dispatch_state.episode_since.reset();
            }

            if (auto info = write_queue->current_job_snapshot())
            {
                const long long running_ms = std::chrono::duration_cast<std::chrono::milliseconds>(now - info->since).count();
                if (running_ms > threshold_ms)
                {
                    if (!writer_state.episode_since || *writer_state.episode_since != info->since)
                    {
                        writer_state.episode_since = info->since;
                        writer_state.last_logged_at.reset();
                    }
                    if (!writer_state.last_logged_at || now - *writer_state.last_logged_at >= kLogRepeatInterval)
                    {
                        Storage::append_lock_trace_log(
                            "write-queue STILL-RUNNING label=\"" + info->label + "\" runningMs=" + std::to_string(running_ms));
                        writer_state.last_logged_at = now;
                    }
                }
                else
                {
                    writer_state.episode_since.reset();
                }
            }
            else
            {
                writer_state.episode_since.reset();
            }

            if (is_dashboard_process)
            {
                const int busy = http_in_flight->load(std::memory_order_relaxed);
                const int total = static_cast<int>(Storage::http_thread_pool_total());
                // Also saturated when every worker the
                // dynamic pool can EVER have is held by a connection
                // (keep-alive idle included), even if fewer requests are
                // in flight than `total`. That is the state in which a new
                // launch/report connection queues with no worker to run it.
                const int workers = Storage::http_workers_busy();
                const int workers_max = static_cast<int>(Storage::http_thread_pool_max());
                if (busy >= total || workers >= workers_max)
                {
                    if (!http_state.episode_since)
                    {
                        http_state.episode_since = now;
                        http_state.last_logged_at.reset();
                    }
                    const long long saturated_ms =
                        std::chrono::duration_cast<std::chrono::milliseconds>(now - *http_state.episode_since).count();
                    if (saturated_ms > threshold_ms
                        && (!http_state.last_logged_at || now - *http_state.last_logged_at >= kLogRepeatInterval))
                    {
                        Storage::append_lock_trace_log(
                            "http-pool STILL-SATURATED busy=" + std::to_string(busy) + "/total=" + std::to_string(total)
                            + " workers=" + std::to_string(workers) + "/max=" + std::to_string(workers_max)
                            + " longPolls=" + std::to_string(Storage::http_long_polls_in_flight()) + "/budget="
                            + std::to_string(Storage::http_long_poll_budget()));
                        http_state.last_logged_at = now;
                    }
                }
                else
                {
                    http_state.episode_since.reset();
                }
            }

            const long long escalate_ms = Storage::hang_watchdog_escalate_ms();
            const std::string pid_text = std::to_string(Storage::current_process_id());

            // (4) slow-io STILL-RUNNING — see this function's own header
            // comment.
            std::vector<Storage::HangStall> health_stalls; // Replaces the registry's list at the end of this tick
            {
                const std::vector<Storage::SlowIoSpans::Info> spans = Storage::slow_io_spans().snapshot();
                std::vector<std::pair<const Storage::SlowIoSpans::Info*, long long>> overdue;
                bool any_past_escalation = false;
                for (const auto& span : spans)
                {
                    const long long running_ms = std::chrono::duration_cast<std::chrono::milliseconds>(now - span.since).count();
                    const long long budget_ms = span.budget.count();
                    if (running_ms > budget_ms + threshold_ms)
                    {
                        overdue.emplace_back(&span, running_ms);
                    }
                    if (running_ms > budget_ms + escalate_ms)
                    {
                        any_past_escalation = true;
                    }
                }
                std::sort(overdue.begin(), overdue.end(), [](const auto& a, const auto& b) { return a.first->since < b.first->since; });
                std::erase_if(slow_io_last_logged, [&](const auto& entry) {
                    return std::none_of(overdue.begin(), overdue.end(), [&](const auto& o) { return o.first->id == entry.first; });
                });

                std::size_t logged_this_tick = 0;
                for (const auto& [span, running_ms] : overdue)
                {
                    if (logged_this_tick >= kMaxSlowIoLinesPerTick)
                    {
                        break; // still due -- logged on a later tick, oldest first
                    }
                    const auto last = slow_io_last_logged.find(span->id);
                    if (last != slow_io_last_logged.end() && now - last->second < kLogRepeatInterval)
                    {
                        continue;
                    }
                    Storage::append_lock_trace_log(
                        "slow-io STILL-RUNNING label=\"" + span->label + "\" site=\"" + span->site + "\" runningMs="
                        + std::to_string(running_ms) + " budgetMs=" + std::to_string(span->budget.count()) + " tid="
                        + thread_id_to_string(span->tid) + " pid=" + pid_text + " overdue=" + std::to_string(overdue.size()));
                    slow_io_last_logged[span->id] = now;
                    ++logged_this_tick;
                }

                if (any_past_escalation)
                {
                    if (!slow_io_dumped_this_episode)
                    {
                        // Set before the write, same reasoning as (1)'s own
                        // dump: a failed/slow dump never retries per tick.
                        slow_io_dumped_this_episode = true;
                        if (auto dump = write_hang_dump_if_opted_in())
                        {
                            slow_io_dump_path = utf8_string(dump->path);
                            Storage::append_lock_trace_log(
                                "slow-io hang-dump path=\"" + utf8_string(dump->path) + "\" bytes=" + std::to_string(dump->size_bytes)
                                + Storage::describe_dump_identity(*dump));
                        }
                    }
                    // Health flags: only spans past escalation (a slow-io span
                    // is allowed to be slow; the log line above covers merely
                    // overdue ones). Oldest first, like the log lines.
                    for (const auto& [span, running_ms] : overdue)
                    {
                        if (running_ms > span->budget.count() + escalate_ms)
                        {
                            health_stalls.push_back(Storage::HangStall{
                                .kind = "slow-io",
                                .name = span->label,
                                .site = span->site,
                                .age_ms = running_ms,
                                .limit_ms = span->budget.count() + escalate_ms,
                                .severity = "critical",
                                .dump_path = slow_io_dump_path,
                            });
                        }
                    }
                }
                else
                {
                    slow_io_dumped_this_episode = false;
                    slow_io_dump_path.clear();
                }
            }

            // (5) periodic STALLED — see this function's own header
            // comment.
            {
                const std::vector<Storage::ProgressTripwire::Info> slots = Storage::progress_tripwire().snapshot();
                std::erase_if(tripwire_states, [&](const auto& entry) {
                    return std::none_of(slots.begin(), slots.end(), [&](const auto& slot) { return slot.identity == entry.first; });
                });
                for (const auto& slot : slots)
                {
                    TripwireSlotState& state = tripwire_states[slot.identity];
                    const long long age_ms = std::chrono::duration_cast<std::chrono::milliseconds>(now - slot.last_tick).count();
                    const long long cadence_ms = slot.cadence.count();
                    const long long limit_ms = std::max(cadence_ms * 3, threshold_ms);
                    if (age_ms <= limit_ms)
                    {
                        state.episode_tick.reset();
                        continue;
                    }
                    if (!state.episode_tick || *state.episode_tick != slot.last_tick)
                    {
                        state.episode_tick = slot.last_tick;
                        state.last_logged_at.reset();
                        state.dumped_this_episode = false;
                        state.dump_path.clear();
                    }
                    if (!state.last_logged_at || now - *state.last_logged_at >= kLogRepeatInterval)
                    {
                        Storage::append_lock_trace_log(
                            "periodic STALLED name=\"" + slot.name + "\" ageMs=" + std::to_string(age_ms) + " cadenceMs="
                            + std::to_string(cadence_ms) + " limitMs=" + std::to_string(limit_ms) + " pid=" + pid_text);
                        state.last_logged_at = now;
                    }
                    if (!state.dumped_this_episode && age_ms > std::max(limit_ms, escalate_ms))
                    {
                        state.dumped_this_episode = true;
                        if (auto dump = write_hang_dump_if_opted_in())
                        {
                            state.dump_path = utf8_string(dump->path);
                            Storage::append_lock_trace_log(
                                "periodic hang-dump name=\"" + slot.name + "\" path=\"" + utf8_string(dump->path) + "\" bytes="
                                + std::to_string(dump->size_bytes) + Storage::describe_dump_identity(*dump));
                        }
                    }
                    health_stalls.push_back(Storage::HangStall{
                        .kind = "periodic",
                        .name = slot.name,
                        .site = "",
                        .age_ms = age_ms,
                        .limit_ms = limit_ms,
                        .severity = age_ms > std::max(limit_ms, escalate_ms) ? "critical" : "warn",
                        .dump_path = state.dump_path,
                    });
                    if (!hang_exit_requested)
                    {
                        // Read only while something is actually stale (a
                        // plain config.json read, no lock) — a live
                        // Settings edit takes effect without a restart.
                        const int exit_after_seconds = Orchestrator::resolve_hang_exit_after_seconds().seconds;
                        if (exit_after_seconds > 0 && age_ms > std::max(limit_ms, static_cast<long long>(exit_after_seconds) * 1000))
                        {
                            hang_exit_requested = true;
                            Storage::append_lock_trace_log(
                                "hang-exit requested name=\"" + slot.name + "\" ageMs=" + std::to_string(age_ms)
                                + " hangExitAfterSeconds=" + std::to_string(exit_after_seconds) + " pid=" + pid_text);
                            if (!Storage::invoke_hang_stop_handler("hang"))
                            {
                                Storage::append_lock_trace_log(
                                    "hang-exit skipped: no stop handler registered in this process (not the http daemon) pid="
                                    + pid_text);
                            }
                        }
                    }
                }
            }

            // publish this tick's verdict --
            // the whole list is replaced, so a recovered thread clears
            // within one tick and a healthy daemon reports nothing.
            Storage::hang_health().set_stalls(std::move(health_stalls));

            // Lead over its context threshold with no successor for 30 min:
            // one posted (never awaited) write-queue job per interval.
            // The dashboard daemon only -- this watchdog runs in every
            // kaarne.exe, and the board's leads are machine-wide (the DB).
            if (is_dashboard_process && now - lead_last_check >= std::chrono::milliseconds(lead_stall_check_interval_ms()))
            {
                lead_last_check = now;
                post_lead_stall_check(*write_queue, lead_state, lead_no_successor_threshold_ms());
            }
        }
    }

    void Server::enqueue_ingest_job(Indexing::RemoteIngestJob job, std::shared_ptr<const Embedding::Provider> provider_keepalive)
    {
        {
            const std::lock_guard lock(ingest_queue_->mutex);
            ingest_queue_->jobs.push_back(QueuedIngestJob{std::move(job), std::move(provider_keepalive)});
        }
        ingest_queue_->cv.notify_one();
    }

    std::expected<nlohmann::json, Error> Server::handle_ingest_negotiate(
        Storage::Database& db, const nlohmann::json& body, const CallContext& context)
    {
        auto repo_arg = Tools::invalid_params(
            require_field<std::string>(body, "repo"), "negotiate requires a string `repo` (canonical \"workspace_slug/repo_key\")");
        if (!repo_arg)
        {
            return std::unexpected(std::move(repo_arg).error());
        }
        if (!Storage::parse_canonical_repo(*repo_arg))
        {
            return std::unexpected(make_invalid_params(
                "\"" + *repo_arg + "\" is not a canonical \"workspace_slug/repo_key\" repo identity"));
        }

        // "repo registration precedes ingest" — negotiate
        // never creates a repo or a workspace, unlike stdio's index/
        // index_directory. authorize_repo_target is always the full HTTP
        // check here (ingest has no stdio transport to special-case).
        //
        // `repo` is a NAME, read through the one resolver: an old name
        // of a renamed or moved repo answers to its one row (authorized on the row's seed), and the session,
        // the plan and the job below all take the row's own seed -- never a second repo row from the string.
        // A name nothing answers to keeps authorize_repo_target's "never been indexed" answer.
        auto named = Tools::find_named_repo(db, *repo_arg, context, Storage::Role::Contributor);
        if (!named)
        {
            return std::unexpected(std::move(named).error());
        }
        if (!*named)
        {
            if (auto authz = Tools::authorize_repo_target(db, *repo_arg, context, Storage::Role::Contributor); !authz)
            {
                return std::unexpected(std::move(authz).error());
            }
        }
        // A repo a phased job holds (under any of its names) takes no upload.
        if (*named)
        {
            auto holder = Tools::find_job_holding_named_repo(db, (*named)->repo_id, (*named)->root_path, (*named)->live_name);
            if (!holder)
            {
                return std::unexpected(std::move(holder).error());
            }
            if (*holder)
            {
                return std::unexpected(make_invalid_params("job " + **holder + " in progress: repo " + (*named)->live_name + " is held until it ends"));
            }
        }
        const std::optional<std::int64_t> repo_id =
            *named ? std::optional<std::int64_t>((*named)->repo_id) : std::nullopt;
        if (!repo_id)
        {
            // Unreachable in practice — authorize_repo_target already
            // fails first when the repo doesn't exist — but the type is
            // std::optional, not a guarantee, so this stays a real check
            // rather than an unchecked dereference.
            return std::unexpected(make_invalid_params("\"" + *repo_arg + "\" has never been registered — run --add-repo first"));
        }

        auto manifest_field = Tools::invalid_params(
            require_field<nlohmann::json>(body, "manifest"), "negotiate requires a `manifest` array of {path, blobId, byteLen}");
        if (!manifest_field)
        {
            return std::unexpected(std::move(manifest_field).error());
        }
        if (!manifest_field->is_array())
        {
            return std::unexpected(make_invalid_params("`manifest` must be an array"));
        }

        std::vector<Sessions::ManifestEntry> manifest;
        std::vector<std::string> refused_paths;
        manifest.reserve(manifest_field->size());
        for (const auto& item : *manifest_field)
        {
            if (!item.is_object() || !item.contains("path") || !item.at("path").is_string() || !item.contains("blobId") ||
                !item.at("blobId").is_string() || !item.contains("byteLen") || !item.at("byteLen").is_number_unsigned())
            {
                return std::unexpected(
                    make_invalid_params("every `manifest` entry must be {path: string, blobId: string, byteLen: unsigned number}"));
            }
            Sessions::ManifestEntry entry{
                .path = item.at("path").get<std::string>(),
                .blob_id = item.at("blobId").get<std::string>(),
                .byte_len = item.at("byteLen").get<std::size_t>(),
            };
            // A path with
            // a dot-prefixed component or a denylisted secret name never
            // enters the session manifest — so the blob route refuses its
            // blob ("not part of this session's negotiated manifest") and its
            // content never reaches the `blob` table. Reported back, and
            // treated as absent at commit (a previously-indexed copy is
            // forgotten).
            if (Indexing::classify_path_for_index(entry.path) != Indexing::IndexRefusal::None)
            {
                refused_paths.push_back(entry.path);
                continue;
            }
            manifest.push_back(std::move(entry));
        }

        std::vector<std::string> blob_ids;
        blob_ids.reserve(manifest.size());
        for (const auto& entry : manifest)
        {
            blob_ids.push_back(entry.blob_id);
        }
        auto want_blobs = Storage::missing_blob_ids(db, blob_ids);
        if (!want_blobs)
        {
            return std::unexpected(make_internal_error(want_blobs.error().message));
        }

        Sessions::IngestSession session;
        session.principal_id = context.principal->principal_id;
        session.repo_id = *repo_id;
        session.repo_root = (*named)->root_path; // the row's seed
        session.manifest = manifest;

        const std::string session_id = session_registry_->create(std::move(session));

        nlohmann::json refused_sample = nlohmann::json::array();
        for (std::size_t i = 0; i < refused_paths.size() && i < 10; ++i)
        {
            refused_sample.push_back(refused_paths[i]);
        }
        return nlohmann::json{
            {"sessionId", session_id},
            {"wantBlobs", *want_blobs},
            {"ttlMs", session_registry_->ttl().count()},
            {"refused", nlohmann::json{{"count", refused_paths.size()}, {"paths", refused_sample}}},
        };
    }

    std::expected<void, Error> Server::handle_ingest_blob(
        Storage::Database& db, std::string_view session_id, std::string_view blob_id, std::string_view body,
        const CallContext& context)
    {
        auto session = session_registry_->touch(std::string(session_id));
        if (!session)
        {
            return std::unexpected(make_not_found("ingest session not found or expired"));
        }
        if (session->principal_id != context.principal->principal_id)
        {
            return std::unexpected(make_forbidden("this ingest session belongs to a different principal"));
        }

        const bool blob_in_manifest =
            std::any_of(session->manifest.begin(), session->manifest.end(), [&](const Sessions::ManifestEntry& entry) {
                return entry.blob_id == blob_id;
            });
        if (!blob_in_manifest)
        {
            return std::unexpected(make_invalid_params("blob_id is not part of this session's negotiated manifest"));
        }

        // The per-blob cap (32 MB) — tighter than
        // the general request-body ceiling set_payload_max_length already
        // enforces (100 MB): one oversized file
        // shouldn't be allowed to consume most of that shared ceiling.
        constexpr std::size_t kMaxBlobBytes = 32 * 1024 * 1024;
        if (body.size() > kMaxBlobBytes)
        {
            return std::unexpected(make_payload_too_large("blob exceeds the 32 MB per-blob limit"));
        }

        // Content-addressing's own integrity check: a mismatch means the upload is corrupt or the caller
        // computed the wrong id, either way not something to silently
        // store under the wrong key.
        if (sha256_hex(body) != blob_id)
        {
            return std::unexpected(make_invalid_params("uploaded content's sha256 does not match the claimed blob_id"));
        }

        // A config.json-like manifest entry whose content
        // carries a token-shaped key is a denylisted secret — refused BEFORE
        // store_blob, so it never reaches the `blob` table. (Dot paths and
        // denylisted names were already dropped from the manifest at
        // negotiate.) Kaarne's own kaarne-index client filters these out
        // before upload; this refusal is for any other client.
        const bool denied_secret =
            std::any_of(session->manifest.begin(), session->manifest.end(), [&](const Sessions::ManifestEntry& entry) {
                return entry.blob_id == blob_id && Indexing::is_denied_secret_content(entry.path, body);
            });
        if (denied_secret)
        {
            return std::unexpected(make_invalid_params(
                "blob refused: its manifest path is a config file carrying a token-shaped key (secrets denylist) — it is never stored "
                "or indexed; drop it from the manifest"));
        }

        // Storage::retry_on_busy:
        // `db` here is genuinely a SECOND, independent connection when
        // ingest_db_ exists (see its Server.hpp comment) — a transient
        // SQLITE_BUSY on this write is therefore an expected outcome of
        // real cross-connection contention, not the pathological "worst
        // case" Retry.hpp's own header comment warns about for call sites
        // that retry against the single dispatch_mutex_-serialized db().
        if (auto stored = Storage::retry_on_busy([&] { return Storage::store_blob(db, blob_id, body); }); !stored)
        {
            return std::unexpected(make_internal_error(stored.error().message));
        }

        session_registry_->record_blob_received(std::string(session_id), std::string(blob_id));
        return {};
    }

    std::expected<nlohmann::json, Error> Server::handle_ingest_commit(
        Storage::Database& db, std::string_view session_id, const CallContext& context)
    {
        auto session = session_registry_->touch(std::string(session_id));
        if (!session)
        {
            return std::unexpected(make_not_found("ingest session not found or expired"));
        }
        if (session->principal_id != context.principal->principal_id)
        {
            return std::unexpected(make_forbidden("this ingest session belongs to a different principal"));
        }

        // Re-checked, not assumed from negotiate time: a role revoked
        // mid-upload shouldn't still be able to commit.
        if (auto authz = Tools::authorize_repo_target(db, session->repo_root, context, Storage::Role::Contributor); !authz)
        {
            return std::unexpected(std::move(authz).error());
        }
        // A job that took the repo since negotiate holds it under its
        // seed (session->repo_root) or its live name (a rename_workspace job holds the old "ws/key").
        {
            auto live = Storage::live_repo_name(db, session->repo_id);
            if (!live)
            {
                return std::unexpected(make_internal_error(live.error().message));
            }
            auto holder = Tools::find_job_holding_named_repo(db, session->repo_id, session->repo_root, live->value_or(std::string{}));
            if (!holder)
            {
                return std::unexpected(std::move(holder).error());
            }
            if (*holder)
            {
                return std::unexpected(
                    make_invalid_params("job " + **holder + " in progress: repo " + live->value_or(session->repo_root) + " is held until it ends"));
            }
        }

        std::vector<std::string> blob_ids;
        blob_ids.reserve(session->manifest.size());
        for (const auto& entry : session->manifest)
        {
            blob_ids.push_back(entry.blob_id);
        }
        auto still_missing = Storage::missing_blob_ids(db, blob_ids);
        if (!still_missing)
        {
            return std::unexpected(make_internal_error(still_missing.error().message));
        }
        if (!still_missing->empty())
        {
            return std::unexpected(
                make_invalid_params("cannot commit: " + std::to_string(still_missing->size()) + " blob(s) not yet uploaded"));
        }

        auto plan = Indexing::plan_remote_ingest(db, session->repo_root, session->manifest);
        if (!plan)
        {
            return std::unexpected(make_internal_error(plan.error().message));
        }

        const std::string task_id = task_registry_->create_task(
            "ingest commit " + session->repo_root, plan->to_index.size() + plan->deletions.size(), context.principal->principal_id,
            /*kind=*/"ingest", session->repo_root);
        // A repo a job holds refuses the commit before anything is queued.
        if (const auto refused = task_registry_->get(task_id); refused && !refused->held_by.empty())
        {
            return std::unexpected(make_invalid_params("job " + refused->held_by + " in progress: repo " + session->repo_root + " is held until it ends"));
        }
        const std::stop_token cancel_token = task_registry_->stop_token_for(task_id);

        Indexing::RemoteIngestJob job;
        // this->db() (not the local `db` parameter above, which may be
        // ingest_db_ -- see this method's own Server.hpp comment): the
        // enqueued background worker always runs against the ONE shared
        // write connection, regardless of which connection this call
        // itself received.
        job.db = &this->db();
        job.write_queue = &write_queue();
        // One snapshot; its keep-alive rides with the queued job.
        const auto embedding = embedding_holder_->snapshot();
        job.provider = embedding->provider.get();
#ifdef KAARNE_ENABLE_THREADING
        job.pool = embedding_pool_.get();
#endif
        job.registry = task_registry_.get();
        job.task_id = task_id;
        job.cancel_token = cancel_token;
        job.repo_root = session->repo_root;
        job.plan = std::move(*plan);
        job.db_mutex = dispatch_mutex_.get();

        enqueue_ingest_job(std::move(job), embedding->provider);
        session_registry_->erase(std::string(session_id));

        return nlohmann::json{{"taskId", task_id}};
    }
} // namespace kaarne::Mcp
