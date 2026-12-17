// SPDX-License-Identifier: AGPL-3.0-or-later
// See AdoptBuildFolders.hpp.

#include "kaarne/Brand.hpp"
#include "kaarne/Cli/AdoptBuildFolders.hpp"

#include "kaarne/Orchestrator/AdoptBacklog.hpp"
#include "kaarne/Orchestrator/SessionReapInputs.hpp"
#include "kaarne/ProjectRoot.hpp"
#include "kaarne/Storage/Database.hpp"
#include "kaarne/Utf8Path.hpp"

#include <filesystem>
#include <iostream>
#include <memory>
#include <system_error>

namespace kaarne::Cli
{
    namespace
    {
        const std::string kUsage =
            "usage: " + Brand::brand_command("--adopt-build-folders [--dry-run]    (prints what it would write; writes nothing -- the default)\n"
            "       ") + Brand::brand_command("--adopt-build-folders --confirm      (writes .kaarne-dir.json into the folders that have none; deletes nothing)");
    } // namespace

    int run_adopt_build_folders(const std::vector<std::string>& args, std::ostream& out, std::ostream& err, const AdoptBuildFoldersHooks& hooks)
    {
        bool dry_run = false;
        bool confirm = false;
        for (const std::string& arg : args)
        {
            if (arg == "--dry-run")
            {
                dry_run = true;
            }
            else if (arg == "--confirm")
            {
                confirm = true;
            }
            else
            {
                err << Brand::brand_command("--adopt-build-folders: unrecognized argument \"") << arg << "\"\n" << kUsage << std::endl;
                return 1;
            }
        }
        if (dry_run && confirm)
        {
            err << Brand::brand_command("--adopt-build-folders: --dry-run and --confirm are mutually exclusive") << std::endl;
            return 1;
        }

        using namespace Orchestrator;
        FolderCensusRoots roots;
        if (hooks.roots)
        {
            roots = *hooks.roots;
        }
        else
        {
            roots = resolve_folder_census_roots(resolve_database_path_from_env(kDefaultDatabasePath).path);
        }
        roots.backups_dir.clear(); // the build root and the worktrees root only
        if (roots.build_root.empty())
        {
            err << Brand::brand_command("--adopt-build-folders: no build root is configured") << std::endl;
            return 1;
        }

        // Session rows and the running build jobs: read-only. Without them nothing can be proven not live.
        std::shared_ptr<Storage::Database> db;
        const auto open_database = [&]() -> bool {
            if (db)
            {
                return true;
            }
            const std::string database_path = resolve_database_path_from_env(kDefaultDatabasePath).path;
            std::error_code ec;
            if (!std::filesystem::exists(path_from_utf8(database_path), ec))
            {
                err << Brand::brand_command("--adopt-build-folders: no database at \"") << database_path << "\": the session rows are needed to tell live folders"
                    << std::endl;
                return false;
            }
            auto opened = Storage::Database::open_read_only(database_path);
            if (!opened)
            {
                err << Brand::brand_command("--adopt-build-folders: cannot open \"") << database_path << "\" read-only: " << opened.error().message << std::endl;
                return false;
            }
            db = std::make_shared<Storage::Database>(std::move(*opened));
            return true;
        };
        const std::function<std::optional<std::vector<SessionAgeRecord>>()> load_records = hooks.load_records
            ? hooks.load_records
            : std::function<std::optional<std::vector<SessionAgeRecord>>()>([&]() -> std::optional<std::vector<SessionAgeRecord>> {
                  if (!open_database())
                  {
                      return std::nullopt;
                  }
                  auto records = load_session_age_records(*db);
                  if (!records)
                  {
                      err << Brand::brand_command("--adopt-build-folders: could not read agent_session rows: ") << records.error().message << std::endl;
                      return std::nullopt;
                  }
                  return std::move(*records);
              });
        const std::function<std::optional<ReclaimLiveSignals>()> load_live = hooks.load_live
            ? hooks.load_live
            : std::function<std::optional<ReclaimLiveSignals>()>([&]() -> std::optional<ReclaimLiveSignals> {
                  if (!open_database())
                  {
                      return std::nullopt;
                  }
                  std::optional<std::vector<std::pair<std::string, std::string>>> jobs;
                  if (auto active = load_active_build_jobs(*db))
                  {
                      jobs = std::move(*active);
                  }
                  return gather_reclaim_live_signals(roots.build_root, std::move(jobs));
              });

        auto records = load_records();
        if (!records)
        {
            return 1;
        }
        auto live = load_live();
        if (!live)
        {
            return 1;
        }

        ReclaimContext context;
        context.roots = roots;
        context.records = std::move(*records);
        context.live = std::move(*live);
        context.retention = hooks.retention.value_or(ReclaimRetention{});
        context.now = hooks.now.value_or(std::chrono::system_clock::now());
        context.pid_alive = hooks.pid_alive;
        context.lock_held = hooks.lock_held;

        const FolderCensus census = run_folder_census(roots, context.now);
        const AdoptPlan plan = build_adopt_plan(census, context);
        for (const std::string& line : format_adopt_plan(plan, !confirm))
        {
            out << line << '\n';
        }
        if (!confirm)
        {
            out.flush();
            return 0;
        }

        AdoptHooks apply_hooks;
        apply_hooks.refresh_every = hooks.refresh_every;
        apply_hooks.refresh_records = load_records;
        apply_hooks.refresh_live = load_live;
        if (hooks.now)
        {
            const auto fixed = *hooks.now;
            apply_hooks.now = [fixed] { return fixed; };
        }
        else
        {
            apply_hooks.now = [] { return std::chrono::system_clock::now(); };
        }
        const AdoptResult result = apply_adopt_plan(plan, context, apply_hooks);
        for (const std::string& line : format_adopt_result(result))
        {
            out << line << '\n';
        }
        out.flush();
        return result.failed > 0 ? 1 : 0;
    }
} // namespace kaarne::Cli
