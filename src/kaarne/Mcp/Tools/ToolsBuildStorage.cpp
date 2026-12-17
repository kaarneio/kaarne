// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Mcp/Tools/ToolsBuildStorage.hpp"
#include "kaarne/BuildProfile/DaemonBanner.hpp"

#include "kaarne/Orchestrator/ProcessSupervisor.hpp"
#include "kaarne/Platform/Process.hpp"
#include "kaarne/Platform/ProcessTable.hpp"
#include "kaarne/Utf8Path.hpp"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <tuple>
#include <sstream>
#include <system_error>

namespace kaarne::Mcp::Tools::BuildStorage
{
    namespace
    {
#if KAARNE_ENABLE_DEBUG_TOOLS
        [[nodiscard]] bool regular_file_exists(const std::filesystem::path& path)
        {
            std::error_code ec;
            return std::filesystem::is_regular_file(path, ec) && !ec;
        }

        // <root>/bin/<name>.exe or <root>/bin/<name> (Windows / POSIX installs).
        [[nodiscard]] bool has_binary(const std::filesystem::path& root, const std::string& name)
        {
            return regular_file_exists(root / "bin" / (name + ".exe")) || regular_file_exists(root / "bin" / name);
        }
#endif // KAARNE_ENABLE_DEBUG_TOOLS

        // One banner line's backend token: the run of characters after the marker up to whitespace.
        [[nodiscard]] std::string token_after(std::string_view line, std::size_t start)
        {
            std::size_t end = start;
            while (end < line.size() && line[end] != ' ' && line[end] != '\t' && line[end] != '\r' && line[end] != '\n')
            {
                ++end;
            }
            return std::string(line.substr(start, end - start));
        }
    } // namespace

    std::optional<Orchestrator::StorageBackend> parse_backend_value(std::string_view value)
    {
        // The storage.* vocabulary, exactly as spelled there (lowercase): the
        // targets_json encoding must be unambiguous.
        const std::string text(value);
        if (const auto backend = Orchestrator::parse_storage_backend(text); backend && Orchestrator::storage_backend_label(*backend) == text)
        {
            return backend;
        }
        return std::nullopt;
    }

    std::optional<Selection> selection_from_override(std::string_view value)
    {
        const auto backend = parse_backend_value(value);
        if (!backend)
        {
            return std::nullopt;
        }
        Selection selection;
        selection.backend = *backend;
        selection.overridden = true;
        return selection;
    }

#if KAARNE_ENABLE_DEBUG_TOOLS
    std::optional<std::string> profile_refusal(const std::vector<std::string>& storage_backends, Orchestrator::StorageBackend backend)
    {
        const std::string label = Orchestrator::storage_backend_label(backend);
        if (storage_backends.empty())
        {
            if (backend == Orchestrator::StorageBackend::Sqlite)
            {
                return std::nullopt;
            }
            return "build: this session's debug override test_storage=" + label +
                " is not enabled for this repo -- its build profile has no `storageBackends` list (add "
                "\"storageBackends\": [\"sqlite\", \"" + label + "\"] to the committed .kaarne/build.json)";
        }
        if (std::find(storage_backends.begin(), storage_backends.end(), label) != storage_backends.end())
        {
            return std::nullopt;
        }
        return "build: this session's debug override test_storage=" + label + " is not in this repo's build profile `storageBackends` (.kaarne/build.json)";
    }

    const std::array<HeaderProbe, 2>& consumer_header_probes()
    {
        static const std::array<HeaderProbe, 2> probes{{
            {.header = "libpq-fe.h", .dirs = {"include", "include/postgresql"}},
            {.header = "catalog/pg_type_d.h", .dirs = {"include/server", "include/postgresql/server"}},
        }};
        return probes;
    }

    std::optional<std::string> pg_root_refusal(const std::string& root)
    {
        if (root.empty())
        {
            return std::string("build: this session's debug override test_storage=postgres needs the instance setting test_pg_root "
                               "(Settings -> Instance: the Postgres installation root holding bin/ and include/) -- it is not set");
        }
        const std::filesystem::path base = kaarne::path_from_utf8(root);
        std::vector<std::string> missing;
        if (!has_binary(base, "initdb"))
        {
            missing.emplace_back("bin/initdb[.exe]");
        }
        // The test fixture's cluster (HANDOFF-storage6) starts/stops via pg_ctl.
        if (!has_binary(base, "pg_ctl"))
        {
            missing.emplace_back("bin/pg_ctl[.exe]");
        }
        if (!has_binary(base, "postgres"))
        {
            missing.emplace_back("bin/postgres[.exe]");
        }
        // The consumer's own header list (Cmake/Deps/Postgres.cmake):
        // each header independently, first matching directory wins.
        for (const HeaderProbe& probe : consumer_header_probes())
        {
            const bool found = std::any_of(probe.dirs.begin(), probe.dirs.end(), [&](std::string_view dir) {
                return regular_file_exists(base / kaarne::path_from_utf8(std::string(dir)) / kaarne::path_from_utf8(std::string(probe.header)));
            });
            if (!found)
            {
                missing.push_back(std::string(probe.dirs[0]) + "/" + std::string(probe.header) + " (or " + std::string(probe.dirs[1]) + "/" +
                    std::string(probe.header) + ")");
            }
        }
        if (missing.empty())
        {
            return std::nullopt;
        }
        std::string list;
        for (const auto& item : missing)
        {
            list += (list.empty() ? "" : ", ") + item;
        }
        return "build: debug override test_storage=postgres: the instance setting test_pg_root \"" + root + "\" is missing " + list +
            " (Settings -> Instance)";
    }
#endif // KAARNE_ENABLE_DEBUG_TOOLS

    bool emits_configure_marker(const Selection& selection, std::string_view action)
    {
        // An active override's configure/all only. A job without one leaves
        // the cache (and its legacy output) as it was.
        return records_provenance(selection) && (action == "configure" || action == "all");
    }

    std::vector<std::pair<std::string, std::string>> env_overrides(const Selection& selection, std::string_view action)
    {
        std::vector<std::pair<std::string, std::string>> out{{std::string(kTestStorageEnv), selection.label()}};
        if (selection.postgres() && !selection.pg_root.empty())
        {
            out.emplace_back(std::string(kPgRootEnv), selection.pg_root);
        }
        if (emits_configure_marker(selection, action))
        {
            out.emplace_back(std::string(kBuildStorageEnv), selection.label());
        }
        return out;
    }

    std::vector<std::string> env_removals(const Selection& selection, std::string_view action)
    {
        std::vector<std::string> out;
        if (!(selection.postgres() && !selection.pg_root.empty()))
        {
            out.emplace_back(kPgRootEnv);
        }
        if (!emits_configure_marker(selection, action))
        {
            out.emplace_back(kBuildStorageEnv);
        }
        return out;
    }

    std::string target_for(Orchestrator::StorageBackend backend)
    {
        return std::string(kTargetPrefix) + Orchestrator::storage_backend_label(backend);
    }

    std::optional<Orchestrator::StorageBackend> backend_from_targets(const std::vector<std::string>& targets)
    {
        for (const auto& target : targets)
        {
            if (target.starts_with(kTargetPrefix))
            {
                if (const auto backend = parse_backend_value(std::string_view(target).substr(kTargetPrefix.size())))
                {
                    return backend;
                }
            }
        }
        return std::nullopt;
    }

    std::vector<std::string> strip_targets(std::vector<std::string> targets)
    {
        std::erase_if(targets, [](const std::string& target) { return target.starts_with(kTargetPrefix); });
        return targets;
    }

    std::string provenance_log_line(const Selection& selection)
    {
        return std::string(kLogLinePrefix) + selection.label() + " source=job-config";
    }

    std::vector<std::string> banner_backends(std::string_view text)
    {
        std::vector<std::string> out;
        std::size_t pos = 0;
        for (auto at = text.find(kBannerMarker, pos); at != std::string_view::npos; at = text.find(kBannerMarker, pos))
        {
            out.push_back(token_after(text, at + kBannerMarker.size()));
            pos = at + kBannerMarker.size();
        }
        return out;
    }

    std::optional<std::string> postgres_gate_log_refusal(std::string_view log_text)
    {
        const std::string postgres_label = Orchestrator::storage_backend_label(Orchestrator::StorageBackend::Postgres);
        const Selection postgres{.backend = Orchestrator::StorageBackend::Postgres, .overridden = true};
        const bool provenance_line = log_text.find(provenance_log_line(postgres)) != std::string_view::npos;
        const auto banners = banner_backends(log_text);
        const bool postgres_banner = std::find(banners.begin(), banners.end(), postgres_label) != banners.end();
        if (!provenance_line && !postgres_banner)
        {
            return std::nullopt;
        }
        return std::string("test storage postgres: the log is a postgres run (") +
            (provenance_line ? "`" + provenance_log_line(postgres) + "`" : "a `" + std::string(kBannerMarker) + postgres_label + "` line") +
            ") -- a postgres run never records a gate attestation in v1 (neither scope=full nor scope=lane); its evidence is the job row and its log";
    }

    bool records_provenance(const Selection& selection)
    {
        return selection.overridden;
    }

    BannerCheck check_banner(const Selection& selection, std::string_view text)
    {
        BannerCheck check;
        if (!records_provenance(selection))
        {
            return check; // legacy job: not checked, its verdict stays the legacy one
        }
        const std::string expected = selection.label();
        if (const auto at = text.find(kBannerMarker); at != std::string_view::npos)
        {
            auto line_start = text.rfind('\n', at);
            line_start = line_start == std::string_view::npos ? 0 : line_start + 1;
            auto line_end = text.find('\n', at);
            line_end = line_end == std::string_view::npos ? text.size() : line_end;
            std::string line(text.substr(line_start, line_end - line_start));
            while (!line.empty() && line.back() == '\r')
            {
                line.pop_back();
            }
            check.banner = std::move(line);
        }
        const auto seen = banner_backends(text);
        for (const auto& backend : seen)
        {
            if (backend != expected)
            {
                check.ok = false;
                check.reason = "the test binary reported backend=" + backend + " but the job config is test storage " + expected;
                return check;
            }
        }
        if (seen.empty())
        {
            check.ok = false;
            check.reason = "the test binary printed no `" + std::string(kBannerMarker) + "...` line -- a job run with test storage " + expected +
                " cannot prove which backend its cases ran on";
        }
        return check;
    }

    std::string gate_verdict_with_banner(const std::string& verdict, const BannerCheck& check)
    {
        if (!check.ok && (verdict == "green" || verdict == "green_after_rerun"))
        {
            return "inconclusive";
        }
        return verdict;
    }

    nlohmann::json summary_json(const Selection& selection, std::string_view log_text, bool test_phase_ran)
    {
        // A step with no doctest phase (configure, a never-spawned job) has no
        // banner to prove: it never records a bannerMismatch.
        BannerCheck check = check_banner(selection, log_text);
        if (!test_phase_ran)
        {
            check.ok = true;
            check.reason.clear();
        }
        nlohmann::json out{
            {"backend", selection.label()},
            {"pgRoot", selection.postgres() && !selection.pg_root.empty() ? nlohmann::json(selection.pg_root) : nlohmann::json(nullptr)},
            {"banner", check.banner.empty() ? nlohmann::json(nullptr) : nlohmann::json(check.banner)},
        };
        if (!check.ok)
        {
            out["bannerMismatch"] = check.reason;
        }
        return out;
    }

    // ----------------------------------------------------------------------
    // G4 -- the PG cluster reaper (header comment).
    // ----------------------------------------------------------------------
    namespace
    {
        std::mutex& pg_ctl_runner_mutex()
        {
            static std::mutex mutex;
            return mutex;
        }
        PgCtlRunner& pg_ctl_runner_override()
        {
            static PgCtlRunner runner;
            return runner;
        }

        [[nodiscard]] int run_pg_ctl_production(const std::vector<std::string>& argv)
        {
            if (argv.empty())
            {
                return -1;
            }
            Platform::CommandSpec command;
            command.program = Platform::CommandArg(argv.front());
            for (std::size_t i = 1; i < argv.size(); ++i)
            {
                command.args.emplace_back(argv[i]);
            }
            auto process = Orchestrator::AgentProcess::spawn(command, "pg-cluster-reap");
            if (!process)
            {
                return -1;
            }
            const auto exit_code = (*process)->wait(30000);
            if (!exit_code)
            {
                (*process)->kill(); // this child's own handle, never by name
                (void)(*process)->wait(5000);
                return -1;
            }
            return *exit_code;
        }

        [[nodiscard]] int run_pg_ctl(const std::vector<std::string>& argv)
        {
            PgCtlRunner runner;
            {
                std::lock_guard<std::mutex> lock(pg_ctl_runner_mutex());
                runner = pg_ctl_runner_override();
            }
            return runner ? runner(argv) : run_pg_ctl_production(argv);
        }

        [[nodiscard]] std::string image_basename(std::string_view image)
        {
            const std::size_t slash = image.find_last_of("/\\");
            return std::string(slash == std::string_view::npos ? image : image.substr(slash + 1));
        }

        [[nodiscard]] long long to_ll(const std::string& text)
        {
            try
            {
                return std::stoll(text);
            }
            catch (...)
            {
                return 0;
            }
        }
        [[nodiscard]] unsigned long long to_ull(const std::string& text)
        {
            try
            {
                return std::stoull(text);
            }
            catch (...)
            {
                return 0;
            }
        }

        // Whether `child` is lexically inside `root` (component-wise, so "/a/bc" is not inside "/a/b").
        [[nodiscard]] bool path_under(const std::filesystem::path& child, const std::filesystem::path& root)
        {
            const auto c = child.lexically_normal();
            const auto r = root.lexically_normal();
            auto ci = c.begin();
            for (auto ri = r.begin(); ri != r.end(); ++ri)
            {
                if (ri->empty())
                {
                    continue; // trailing separator
                }
                if (ci == c.end() || !Platform::same_image_path(ci->string(), ri->string()))
                {
                    return false;
                }
                ++ci;
            }
            return true;
        }
    } // namespace

    namespace
    {
        PgGoneCheck& pg_gone_check_override()
        {
            static PgGoneCheck check;
            return check;
        }
        [[nodiscard]] bool proven_gone(long long pid, unsigned long long token, std::chrono::milliseconds bound)
        {
            PgGoneCheck check;
            {
                std::lock_guard<std::mutex> lock(pg_ctl_runner_mutex());
                check = pg_gone_check_override();
            }
            return check ? check(pid, token, bound) : Platform::wait_process_gone(pid, token, bound);
        }
    } // namespace

    void set_pg_gone_check_for_test(PgGoneCheck check)
    {
        std::lock_guard<std::mutex> lock(pg_ctl_runner_mutex());
        pg_gone_check_override() = std::move(check);
    }

    void remove_scratch_tree(const std::filesystem::path& scratch_root, const std::vector<std::filesystem::path>& keep_dirs)
    {
        std::error_code ec;
        if (keep_dirs.empty())
        {
            std::filesystem::remove_all(scratch_root, ec);
            return;
        }
        // A PG cluster directory whose server could not be proven gone (or whose owner still runs) is kept --
        // removing the data dir under a live postmaster is how a cluster leaks. Everything else goes as before.
        const std::filesystem::path pg_dir = scratch_root / "pg";
        for (const auto& entry : std::filesystem::directory_iterator(scratch_root, ec))
        {
            if (entry.path() != pg_dir)
            {
                std::filesystem::remove_all(entry.path(), ec);
            }
        }
        for (const auto& entry : std::filesystem::directory_iterator(pg_dir, ec))
        {
            if (std::find(keep_dirs.begin(), keep_dirs.end(), entry.path()) == keep_dirs.end())
            {
                std::filesystem::remove_all(entry.path(), ec);
            }
        }
    }

    void set_pg_ctl_runner_for_test(PgCtlRunner runner)
    {
        std::lock_guard<std::mutex> lock(pg_ctl_runner_mutex());
        pg_ctl_runner_override() = std::move(runner);
    }

    PgClusterIdentity parse_pg_cluster_identity(std::string_view text)
    {
        PgClusterIdentity id;
        std::size_t pos = 0;
        while (pos <= text.size())
        {
            std::size_t end = text.find('\n', pos);
            if (end == std::string_view::npos)
            {
                end = text.size();
            }
            std::string line(text.substr(pos, end - pos));
            pos = end + 1;
            while (!line.empty() && (line.back() == '\r' || line.back() == ' ' || line.back() == '\t'))
            {
                line.pop_back();
            }
            const std::size_t eq = line.find('=');
            if (eq == std::string::npos || eq == 0)
            {
                continue;
            }
            const std::string key = line.substr(0, eq);
            const std::string value = line.substr(eq + 1); // the value keeps any further '='
            if (key == "owner_pid")
            {
                id.owner_pid = to_ll(value);
            }
            else if (key == "owner_token")
            {
                id.owner_token = to_ull(value);
            }
            else if (key == "data")
            {
                id.data = value;
            }
            else if (key == "port")
            {
                id.port = to_ll(value);
            }
            else if (key == "server_pid")
            {
                id.server_pid = to_ll(value);
            }
            else if (key == "server_token")
            {
                id.server_token = to_ull(value);
            }
            else if (key == "server_image")
            {
                id.server_image = value;
            }
        }
        return id;
    }

    std::vector<std::string> PgReapReport::log_lines() const
    {
        std::vector<std::string> lines;
        for (const auto& cluster : clusters)
        {
            lines.push_back("Kaarne: PG CLUSTER " + cluster.outcome + " pid=" + std::to_string(cluster.pid) + " data=" + cluster.data);
        }
        return lines;
    }

    PgReapReport reap_pg_clusters(const std::filesystem::path& scratch_root, const std::string& pg_root)
    {
        using namespace std::chrono_literals;
        PgReapReport report;
        std::error_code ec;
        const std::filesystem::path pg_dir = scratch_root / "pg";
        if (scratch_root.empty() || !std::filesystem::is_directory(pg_dir, ec) || ec)
        {
            return report; // no pg/ (spawn failure, or the job never started a cluster)
        }
        std::vector<std::filesystem::path> dirs;
        for (const auto& entry : std::filesystem::directory_iterator(pg_dir, ec))
        {
            std::error_code type_ec;
            if (entry.is_directory(type_ec) && entry.path().filename().string().starts_with("p"))
            {
                dirs.push_back(entry.path());
            }
        }
        std::sort(dirs.begin(), dirs.end());
        for (const auto& dir : dirs)
        {
            std::ifstream in(dir / "cluster.identity", std::ios::binary);
            if (!in)
            {
                continue; // no record: nothing to prove, nothing to act on
            }
            std::ostringstream buffer;
            buffer << in.rdbuf();
            const PgClusterIdentity id = parse_pg_cluster_identity(buffer.str());
            PgClusterOutcome outcome;
            outcome.pid = id.server_pid;
            outcome.data = id.data;
            const auto finish = [&](std::string label, bool keep) {
                outcome.outcome = std::move(label);
                outcome.keep_dir = keep;
                if (keep)
                {
                    report.keep_dirs.push_back(dir);
                }
                report.clusters.push_back(outcome);
            };

            if (id.has_owner() && Platform::is_same_process_alive(id.owner_pid, id.owner_token))
            {
                finish("owner-alive", true); // the owning test process still runs: its cluster is not ours to reap
                continue;
            }
            if (!id.has_server())
            {
                finish("unidentified", false);
                continue;
            }
            if (!Platform::is_same_process_alive(id.server_pid, id.server_token))
            {
                finish("gone", false); // dead, or the pid was reused by a different process: not ours to touch
                continue;
            }
            if (id.data.empty() || !path_under(std::filesystem::path(kaarne::path_from_utf8(id.data)), scratch_root))
            {
                finish("foreign-data", true); // a record naming a data dir outside this job's scratch: never act on it
                continue;
            }
            const std::string live_image = Platform::process_image_path(id.server_pid);
            if (live_image.empty() || !Platform::same_image_path(image_basename(live_image), image_basename(id.server_image)))
            {
                finish("image-mismatch", true);
                continue;
            }

            const std::filesystem::path bin = std::filesystem::path(kaarne::path_from_utf8(pg_root)) / "bin";
            std::error_code exists_ec;
            const std::filesystem::path pg_ctl = std::filesystem::exists(bin / "pg_ctl.exe", exists_ec) ? bin / "pg_ctl.exe" : bin / "pg_ctl";
            (void)run_pg_ctl({kaarne::utf8_string(pg_ctl), "-D", id.data, "stop", "-m", "fast", "-w"});
            if (proven_gone(id.server_pid, id.server_token, 5s))
            {
                finish("stopped", false);
                continue;
            }
            // Still alive: signal_process proves (pid, token) on the object it signals.
            (void)Platform::signal_process(id.server_pid, id.server_token, Platform::StopSignal::kill);
            if (proven_gone(id.server_pid, id.server_token, 5s))
            {
                finish("killed", false);
            }
            else
            {
                finish("LEAKED", true);
            }
        }
        return report;
    }

    nlohmann::json pg_clusters_json(std::string_view log_text)
    {
        // Only the one banner prefix of DaemonBanner.hpp opens a `PG CLUSTER` line.
        constexpr std::string_view kHead = "PG CLUSTER ";
        nlohmann::json out = nlohmann::json::array();
        std::size_t pos = 0;
        while (pos < log_text.size())
        {
            std::size_t end = log_text.find('\n', pos);
            if (end == std::string_view::npos)
            {
                end = log_text.size();
            }
            std::string_view line = log_text.substr(pos, end - pos);
            pos = end + 1;
            while (!line.empty() && line.back() == '\r')
            {
                line.remove_suffix(1);
            }
            const auto body = kaarne::Build::daemon_banner_body(line);
            if (!body || !body->starts_with(kHead))
            {
                continue;
            }
            line = body->substr(kHead.size());
            const std::size_t pid_at = line.find(" pid=");
            const std::size_t data_at = line.find(" data=");
            if (pid_at == std::string_view::npos || data_at == std::string_view::npos || data_at < pid_at)
            {
                continue;
            }
            out.push_back({{"outcome", std::string(line.substr(0, pid_at))},
                {"pid", to_ll(std::string(line.substr(pid_at + 5, data_at - pid_at - 5)))},
                {"data", std::string(line.substr(data_at + 6))}});
        }
        return out;
    }

    void add_pg_clusters_summary(nlohmann::json& summary, std::string_view log_text)
    {
        if (auto clusters = pg_clusters_json(log_text); !clusters.empty())
        {
            summary["pgClusters"] = std::move(clusters);
        }
    }
} // namespace kaarne::Mcp::Tools::BuildStorage
