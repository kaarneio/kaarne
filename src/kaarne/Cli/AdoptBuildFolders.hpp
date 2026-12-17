// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

//   kaarne --adopt-build-folders [--dry-run | --confirm]
//
// A one-time migration of the folders that exist today without a manifest (Orchestrator/AdoptBacklog.hpp has
// the rules). The default, and --dry-run, only print: one row per census entry of the build root and the
// worktrees root (verdict, place, kind, owner, size, newest write, keepUntil, what would be written or why
// not) and a total line that proves the rows account for every entry and every top-level child of both
// roots. --confirm writes `.kaarne-dir.json` (madeBy "adopted") into exactly the folders that have none, and
// nothing else: it deletes nothing, overwrites nothing and never writes through a junction.
//
// Reads the session rows read-only (Database::open_read_only: never creates, migrates or writes the
// database). Exit codes: 0 ok, 1 a bad argument / unreadable input / a failed write.

#include "kaarne/Orchestrator/FolderCensus.hpp"
#include "kaarne/Orchestrator/ReclaimDecision.hpp"
#include "kaarne/Orchestrator/ReclaimTick.hpp"
#include "kaarne/Orchestrator/Worktree.hpp"

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <iosfwd>
#include <optional>
#include <string>
#include <vector>

namespace kaarne::Cli
{
    // Test seams: every one empty/nullopt in production.
    struct AdoptBuildFoldersHooks
    {
        // The roots to walk (build root, worktrees root; the backups dir is never walked). nullopt = the
        // configured roots (resolve_folder_census_roots).
        std::optional<Orchestrator::FolderCensusRoots> roots;
        // The session rows / the live signals. Empty = the database (read-only) and the process table.
        std::function<std::optional<std::vector<Orchestrator::SessionAgeRecord>>()> load_records;
        std::function<std::optional<Orchestrator::ReclaimLiveSignals>()> load_live;
        std::optional<std::chrono::system_clock::time_point> now; // nullopt = the daemon clock
        std::function<bool(std::int64_t)> pid_alive;               // empty = the real probe
        std::function<std::optional<std::string>(const std::filesystem::path&)> lock_held; // empty = the real probe
        std::optional<Orchestrator::ReclaimRetention> retention;   // nullopt = the default retention
        std::chrono::milliseconds refresh_every{5000};
    };

    int run_adopt_build_folders(const std::vector<std::string>& args, std::ostream& out, std::ostream& err, const AdoptBuildFoldersHooks& hooks = {});
} // namespace kaarne::Cli
