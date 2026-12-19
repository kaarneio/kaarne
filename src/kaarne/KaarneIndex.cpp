// SPDX-License-Identifier: AGPL-3.0-or-later
// The third executable target, linking
// kaarne_core ONLY (see CMakeLists.txt's own comment on this target) — a
// build-enforced guarantee this CLI never grows MCP awareness. Two run
// modes share one binary: local (walks disk, writes straight into a local
// Kaarne database, no daemon involved) and remote (KaarneIndexRemote.cpp,
// drives the ingest HTTP wire as a plain client). `--init` is a third,
// unrelated mode: writes/updates a project's `.mcp.json`.

#include "kaarne/Brand.hpp"
#include "kaarne/BuildProfile/ContentProfile.hpp"
#include "kaarne/Env.hpp"
#include "kaarne/Indexing/DirectoryIndexJob.hpp"
#include "kaarne/Indexing/IndexConfig.hpp"
#include "kaarne/KaarneIndexRemote.hpp"
#include "kaarne/KaarneInitHooks.hpp"
#include "kaarne/KaarneInitMcpJson.hpp"
#include "kaarne/Orchestrator/RootsConfig.hpp" // resolve_backup_settings
#include "kaarne/ProjectRoot.hpp"
#include "kaarne/Storage/Database.hpp"
#include "kaarne/Storage/PeriodicBackup.hpp" // backup_before_migration
#include "kaarne/Storage/Schema.hpp"
#include "kaarne/Storage/SymbolStore.hpp"
#include "kaarne/Storage/Retry.hpp"
#include "kaarne/Storage/WorkspaceStore.hpp"
#include "kaarne/Tasks/TaskRegistry.hpp"
#include "kaarne/Utf8Path.hpp"
#include "kaarne/Version.hpp"

#include <nlohmann/json.hpp>

#include <expected>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <optional>
#include <sstream>
#include <string>
#include <vector>

namespace
{
    // Same three-tier path resolution/ensure_schema pattern as
    // AdminCli.cpp's own open_admin_database — duplicated rather than
    // shared, since this CLI cannot link kaarne_mcp (AdminCli.cpp lives in
    // the Kaarne executable, which does) and the whole function is four
    // lines.
    [[nodiscard]] std::expected<kaarne::Storage::Database, std::string> open_database()
    {
        // The same resolution Server::create uses (a private KAARNE_HOME owns its database).
        const std::string database_path = kaarne::resolve_database_path_from_env(kaarne::kDefaultDatabasePath).path;
        std::error_code ec;
        std::filesystem::create_directories(kaarne::path_from_utf8(database_path).parent_path(), ec);

        auto db = kaarne::Storage::Database::create(database_path);
        if (!db)
        {
            return std::unexpected("could not open database at \"" + database_path + "\": " + db.error().message);
        }
        // A copy before any schema step; refuses rather than migrate without one.
        if (auto copied = kaarne::Storage::backup_before_migration(*db, database_path, [&database_path] {
                return kaarne::path_from_utf8(kaarne::Orchestrator::resolve_backup_settings(database_path).dir);
            });
            !copied)
        {
            return std::unexpected("refusing to migrate the database schema: " + copied.error().message);
        }
        if (auto schema = kaarne::Storage::ensure_schema(*db); !schema)
        {
            return std::unexpected(schema.error().message);
        }
        return std::move(*db);
    }

    // Local mode runs the existing pipeline in-process, no
    // daemon involved — `plan_directory_index` (Indexing::) is already
    // synchronous and side-effect-free; this just needs somewhere to put
    // its progress. A private, throwaway TaskRegistry (the cheapest
    // option, zero code change) gives run_directory_index
    // the progress-reporting object it unconditionally expects, without
    // this CLI needing a whole Server or an MCP-visible taskId.
    int run_local_index(
        const std::string& workspace, const std::string& repo, const std::string& extension, const std::string& language,
        const std::string& path, const std::optional<std::string>& depth)
    {
        const std::filesystem::path root{path};
        std::error_code exists_ec;
        if (!std::filesystem::is_directory(root, exists_ec) || exists_ec)
        {
            std::cerr << "kaarne-index: not a directory: " << path << std::endl;
            return 1;
        }

        auto db = open_database();
        if (!db)
        {
            std::cerr << "kaarne-index: " << db.error() << std::endl;
            return 1;
        }

        // find_or_create_workspace
        // and create_repo are both RW-hybrids — routed through
        // Storage::retry_on_busy instead of calling Storage directly, same
        // as AdminCli.cpp's own conversion.
        // WriteQueue now owns its Database outright (moved in) and
        // spins up a real writer thread, so it can no longer be used as a
        // temporary wrapper over this function's own `*db` — this whole
        // function keeps reading/writing `*db` directly afterward
        // (plan_directory_index, job.db = &*db below), which a
        // move-in-only WriteQueue would break. retry_on_busy is the
        // right-sized fallback: same BUSY-retry protection, no ownership
        // conflict, and this CLI has nothing else contending over `*db`
        // anyway.
        // The name goes through the name resolver first. A repo that
        // already answers to it (live, through rename_map, or by its legacy root_path while bound to a
        // workspace) is indexed under its own id seed and left where it is: create_repo's root_path conflict
        // flips workspace_id (a moved repo went back) and a new name inserted a second row. Only a name
        // nothing answers to creates, and a renamed workspace slug is refused, never re-created.
        std::string repo_root = workspace + "/" + repo;
        auto resolved = kaarne::Storage::resolve_repo_name(*db, repo_root);
        if (!resolved)
        {
            std::cerr << "kaarne-index: " << resolved.error().message << std::endl;
            return 1;
        }
        const bool bound_repo = *resolved && ((*resolved)->workspace_id || (*resolved)->matched_by != kaarne::Storage::RepoNameMatch::Legacy);
        if (bound_repo)
        {
            repo_root = (*resolved)->root_path;
            if (!(*resolved)->note.empty())
            {
                std::cout << "kaarne-index: " << (*resolved)->note << std::endl;
            }
        }
        else
        {
            auto slug = kaarne::Storage::resolve_workspace_slug(*db, workspace);
            if (!slug)
            {
                std::cerr << "kaarne-index: " << slug.error().message << std::endl;
                return 1;
            }
            if (*slug && (*slug)->renamed)
            {
                std::cerr << "kaarne-index: workspace " << (*slug)->note << " -- pass --workspace " << (*slug)->slug << "; nothing was created"
                          << std::endl;
                return 1;
            }
            auto workspace_id = kaarne::Storage::retry_on_busy([&]() { return kaarne::Storage::find_or_create_workspace(*db, workspace); });
            if (!workspace_id)
            {
                std::cerr << "kaarne-index: " << workspace_id.error().message << std::endl;
                return 1;
            }
            auto repo_id = kaarne::Storage::retry_on_busy([&]() { return kaarne::Storage::create_repo(*db, workspace, repo); });
            if (!repo_id)
            {
                std::cerr << "kaarne-index: " << repo_id.error().message << std::endl;
                return 1;
            }
        }

        // `--depth declarations` is the explicit-argument tier
        // of the depth precedence (argument > <root>/.kaarne/index.json > full).
        kaarne::Indexing::IndexConfigArgs config_args;
        config_args.depth = depth;
        auto plan = kaarne::Indexing::plan_directory_index(
            *db, root, extension, repo_root, {}, /*local_root=*/{}, /*max_depth=*/std::nullopt, /*first_onboarding=*/false,
            /*walk_budget_entries=*/0, config_args);
        if (!plan)
        {
            std::cerr << "kaarne-index: " << plan.error().message << std::endl;
            return 1;
        }
        for (const auto& warning : plan->warnings)
        {
            std::cout << "kaarne-index: WARNING [" << warning.code << "] " << warning.path << std::endl;
        }
        std::cout << "kaarne-index: indexing " << plan->files.size() << " file(s), removing " << plan->deletions.size()
                  << " deleted file(s) under \"" << repo_root << "\"..." << std::endl;

        // No embedding provider: this CLI is scoped to
        // the extraction pipeline only — a provider needs its own
        // KAARNE_EMBEDDING_* wiring (see Server.cpp's
        // load_embedding_provider_from_env) that this pass didn't extend
        // to kaarne-index. Symbols are indexed either way (embeddings
        // are optional throughout Kaarne); a later `index`
        // MCP-tool call, or a future kaarne-index embedding flag, picks
        // them up.
        kaarne::Tasks::TaskRegistry registry;
        const std::string task_id =
            registry.create_task("kaarne-index " + path, plan->files.size() + plan->deletions.size(), std::nullopt, /*kind=*/"index", repo_root);

        kaarne::Indexing::DirectoryIndexJob job;
        job.db = &*db;
        job.provider = nullptr;
        job.pool = nullptr;
        job.registry = &registry;
        job.task_id = task_id;
        job.cancel_token = registry.stop_token_for(task_id);
        job.files = std::move(plan->files);
        job.deletions = std::move(plan->deletions);
        job.language = language;
        job.repo_label = repo_root;
        // The partial/explicit-full boundaries the plan resolved
        // (absolute stored spelling here -- this CLI passes no local_root).
        job.declarations_prefixes = std::move(plan->declarations_prefixes);
        job.full_prefixes = std::move(plan->full_prefixes);

        kaarne::Indexing::run_directory_index(std::move(job));

        // The daemon refreshes the repo's stored content profile when an index run
        // ends (Server.cpp's directory-index worker); this CLI path wrote the same files, so it refreshes it the
        // same way, with the same function. Best-effort: a failure here is a warning, never the run's exit code.
        if (auto profile_repo_id = kaarne::Storage::find_repo_id(*db, repo_root); !profile_repo_id)
        {
            std::cerr << "kaarne-index: WARNING: content profile not refreshed: " << profile_repo_id.error().message << std::endl;
        }
        else if (*profile_repo_id)
        {
            if (auto refreshed = kaarne::Build::refresh_content_profile(*db, **profile_repo_id); !refreshed)
            {
                std::cerr << "kaarne-index: WARNING: content profile not refreshed: " << refreshed.error().message << std::endl;
            }
        }

        auto progress = registry.get(task_id);
        if (!progress)
        {
            std::cerr << "kaarne-index: internal error — task progress vanished" << std::endl;
            return 1;
        }
        std::cout << "kaarne-index: " << progress->files_processed << "/" << progress->files_total << " file(s) processed ("
                  << progress->files_warned << " warnings, " << progress->files_errored << " errors)" << std::endl;
        for (const auto& warning_message : progress->warnings)
        {
            std::cout << "kaarne-index: WARNING: " << warning_message << std::endl;
        }
        for (const auto& error_message : progress->errors)
        {
            std::cerr << "kaarne-index: ERROR: " << error_message << std::endl;
        }
        return progress->status == kaarne::Tasks::TaskStatus::Failed ? 1 : 0;
    }

    // The two usage lines a refused run prints (stderr, exit 1), and the same lines `-h` / `--help` print first.
    constexpr const char* kShortUsage =
        "usage: kaarne-index --workspace WS --repo KEY --extension .ext [--language LANG] "
        "[--server URL --token TOKEN] [PATH]\n"
        "       kaarne-index --init [--project-root PATH] [--mcp-json PATH] [--command CMD] "
        "[--hooks [--claude-settings PATH] [--workspace WS [--repo KEY]]]";

    // `-h` / `--help`: every argument the two parsers (main's index loop and run_init's loop) accept, to stdout.
    void print_help()
    {
        std::cout << kShortUsage << "\n"
                  << "       kaarne-index --version\n"
                  << "       kaarne-index -h | --help\n"
                  << "\n"
                  << "Index mode (local database, or a running server with --server):\n"
                  << "  --workspace WS         workspace the repo belongs to (required)\n"
                  << "  --repo KEY             repo name within the workspace (required)\n"
                  << "  --extension .ext       file extension to index, with its leading dot (required)\n"
                  << "  --language LANG        language of the indexed files (default: inferred per file)\n"
                  << "  --depth full|declarations\n"
                  << "                         how much of each file to store (local mode only; default: the\n"
                  << "                         project's .kaarne/index.json, else full)\n"
                  << "  --server URL           index into a running server instead of the local database\n"
                  << "  --token TOKEN          access token for --server (required with --server)\n"
                  << "  PATH                   directory to index (default: .)\n"
                  << "\n"
                  << "Init mode (--init writes the project's .mcp.json):\n"
                  << "  --project-root PATH    project root to record (default: the current directory)\n"
                  << "  --mcp-json PATH        file to write (default: ./.mcp.json)\n"
                  << "  --command CMD          server command for a new entry (default: kaarne)\n"
                  << "  --hooks                also write the Claude Code hooks into the settings file\n"
                  << "  --claude-settings PATH settings file for --hooks (default: ./.claude/settings.json)\n"
                  << "  --workspace WS         workspace for the hooks\n"
                  << "  --repo KEY             repo for the hooks (needs --workspace)\n"
                  << "\n"
                  << "Other:\n"
                  << "  --version              print the version and exit\n"
                  << "  -h, --help             print this text and exit\n";
    }

    // Writes KAARNE_PROJECT_ROOT into `.mcp.json`'s env
    // block, in the shape a hand-written file has: an
    // existing `mcpServers.kaarne` entry keeps its command, args, type and
    // other env vars; only the env roots are written (the merge rules,
    // old spellings included, are write_mcp_json_stdio's own). A missing
    // `.mcp.json` or a missing entry gets a minimal stub instead of an
    // error — `--command` names what to put in a stub since this CLI has
    // no reliable way to know where the real kaarne binary lives.
    int run_init(const std::vector<std::string>& args)
    {
        std::string project_root;
        std::string mcp_json_path = "./.mcp.json";
        std::string command{kaarne::Brand::kBinaryName}; // assumes it's on PATH unless told otherwise
        bool write_hooks = false;
        std::string claude_settings_path = "./.claude/settings.json";
        std::string hooks_workspace;
        std::string hooks_repo;
        for (std::size_t i = 0; i < args.size(); ++i)
        {
            if (args[i] == "--help" || args[i] == "-h")
            {
                print_help();
                return 0;
            }
            else if (args[i] == "--project-root" && i + 1 < args.size())
            {
                project_root = args[++i];
            }
            else if (args[i] == "--mcp-json" && i + 1 < args.size())
            {
                mcp_json_path = args[++i];
            }
            else if (args[i] == "--command" && i + 1 < args.size())
            {
                command = args[++i];
            }
            else if (args[i] == "--hooks")
            {
                write_hooks = true;
            }
            else if (args[i] == "--claude-settings" && i + 1 < args.size())
            {
                claude_settings_path = args[++i];
            }
            else if (args[i] == "--workspace" && i + 1 < args.size())
            {
                hooks_workspace = args[++i];
            }
            else if (args[i] == "--repo" && i + 1 < args.size())
            {
                hooks_repo = args[++i];
            }
            else
            {
                std::cerr << "kaarne-index --init: unrecognized argument \"" << args[i] << "\"" << std::endl;
                return 1;
            }
        }
        if (project_root.empty())
        {
            std::error_code cwd_ec;
            project_root = std::filesystem::current_path(cwd_ec).string();
            if (cwd_ec)
            {
                std::cerr << "kaarne-index --init: could not resolve the current directory; pass --project-root explicitly" << std::endl;
                return 1;
            }
        }

        // The merge convention itself lives in
        // KaarneInitMcpJson.cpp (factored out so `kaarne setup`
        // reuses this exact writer instead of a second implementation) —
        // this call site is unchanged in behavior from the inline version
        // it replaces.
        // The stdio Kaarne opens the daemon's database, not one under this project.
        if (auto written = kaarne::write_mcp_json_stdio(mcp_json_path, project_root, command, kaarne::generated_config_repo_root()); !written)
        {
            std::cerr << "kaarne-index --init: " << written.error() << std::endl;
            return 1;
        }

        std::cout << "kaarne-index --init: " << mcp_json_path << " now points KAARNE_PROJECT_ROOT at \"" << project_root << "\"." << std::endl;

        if (write_hooks)
        {
            if (auto rc = kaarne::write_claude_settings_hooks(claude_settings_path, hooks_workspace, hooks_repo); rc != 0)
            {
                return rc;
            }
        }
        return 0;
    }
} // namespace

int main(int argc, char** argv)
{
    std::vector<std::string> args(argv + (argc > 0 ? 1 : 0), argv + argc);
    // Before any other argument is looked at; the same one-source string as every packaged binary.
    if (!args.empty() && args[0] == "--version")
    {
        std::cout << kaarne::kVersion << std::endl;
        return 0;
    }
    if (!args.empty() && args[0] == "--init")
    {
        return run_init(std::vector<std::string>(args.begin() + 1, args.end()));
    }

    std::string workspace;
    std::string repo;
    std::string extension;
    std::string language;
    std::string server;
    std::string token;
    std::string path = ".";
    std::optional<std::string> depth;

    for (std::size_t i = 0; i < args.size(); ++i)
    {
        if (args[i] == "--help" || args[i] == "-h")
        {
            print_help();
            return 0;
        }
        else if (args[i] == "--workspace" && i + 1 < args.size())
        {
            workspace = args[++i];
        }
        else if (args[i] == "--repo" && i + 1 < args.size())
        {
            repo = args[++i];
        }
        else if (args[i] == "--extension" && i + 1 < args.size())
        {
            extension = args[++i];
        }
        else if (args[i] == "--language" && i + 1 < args.size())
        {
            language = args[++i];
        }
        else if (args[i] == "--depth" && i + 1 < args.size())
        {
            depth = args[++i];
        }
        else if (args[i] == "--server" && i + 1 < args.size())
        {
            server = args[++i];
        }
        else if (args[i] == "--token" && i + 1 < args.size())
        {
            token = args[++i];
        }
        else if (!args[i].starts_with("--"))
        {
            path = args[i];
        }
        else
        {
            std::cerr << "kaarne-index: unrecognized argument \"" << args[i] << "\"" << std::endl;
            return 1;
        }
    }

    if (workspace.empty() || repo.empty())
    {
        std::cerr << kShortUsage << std::endl;
        return 1;
    }
    if (extension.empty())
    {
        std::cerr << "kaarne-index: --extension is required (e.g. \".cpp\")" << std::endl;
        return 1;
    }
    // Same footgun as ToolsIndex.cpp's directory-action handler
    // (see its comment) — std::filesystem::path::extension() always
    // returns a leading-dot string, so an extension missing its dot never
    // matches anything and silently indexes zero files instead of erroring.
    // Both run_local_index (-> plan_directory_index -> find_matching_files)
    // and run_remote_index (-> build_manifest -> find_matching_files) share
    // this one arg-parsing choke point, so the guard belongs here once.
    if (!extension.starts_with('.'))
    {
        std::cerr << "kaarne-index: --extension must start with a dot (e.g. \".cpp\", not \"cpp\") — "
                      "got \""
                   << extension << "\", which would silently match zero files rather than erroring" << std::endl;
        return 1;
    }
    if (depth && !kaarne::Indexing::is_valid_index_depth(*depth))
    {
        std::cerr << "kaarne-index: --depth must be \"full\" or \"declarations\", got \"" << *depth << "\"" << std::endl;
        return 1;
    }
    if (depth && !server.empty())
    {
        std::cerr << "kaarne-index: --depth is not supported with --server (the remote ingest always stores full content)" << std::endl;
        return 1;
    }
    if (!server.empty() && token.empty())
    {
        std::cerr << "kaarne-index: --server requires --token too" << std::endl;
        return 1;
    }

    if (!server.empty())
    {
        return kaarne::run_remote_index(server, token, workspace, repo, extension, language, path);
    }
    return run_local_index(workspace, repo, extension, language, path, depth);
}
