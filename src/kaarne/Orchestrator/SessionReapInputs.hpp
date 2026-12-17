// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// The ONE place
// the session-age reaper's inputs are loaded from Kaarne's own DB, shared
// by its three callers (Mcp::Server's periodic reap thread, the admin CLI
// `kaarne --reap-worktrees`, and the read-only `orchestrator(action=
// "worktrees")` census) so they can never disagree on which repos are
// swept or which session rows own a worktree. Worktree.cpp itself stays
// Storage-independent (see its own top comment); this small adapter is
// the Storage-aware half, same "reaches Storage by header" arrangement as
// BuildProfileDetector.cpp (kaarne_core always links kaarne_orchestrator
// and kaarne_storage together).
//
// Every function here is READ-ONLY against the database.

#include "kaarne/Error.hpp"
#include "kaarne/Orchestrator/Worktree.hpp"

#include <cstdint>
#include <expected>
#include <filesystem>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace kaarne::Storage
{
    class Database;
}

namespace kaarne::Orchestrator
{
    // Every agent_session row (all workspaces, quick-chat included -- a
    // quick session's scratch working_dir simply never matches a
    // worktree), mapped to the reaper's flat record shape.
    [[nodiscard]] std::expected<std::vector<SessionAgeRecord>, Error> load_session_age_records(Storage::Database& db);

    // Every repo with a local_root on THIS machine, across every
    // workspace plus the unassigned bucket -- the same set Server's daily
    // sweep already iterates -- de-duplicated by normalized path.
    [[nodiscard]] std::vector<std::filesystem::path> load_local_repo_roots(Storage::Database& db);

    // Every build job that may still own a job-temp folder -- status
    // queued, running or orphaned-alive (a restarted daemon's job whose process still runs) -- as
    // (job id, status). Read-only.
    [[nodiscard]] std::expected<std::vector<std::pair<std::string, std::string>>, Error> load_active_build_jobs(Storage::Database& db);

    // build_root()/census.json (written by the daemon's own background
    // build-census refresher) read back as bytes-per-build-dir, keyed by
    // census_path_key(). nullopt when the file is missing/unparseable --
    // the census tool then reports build bytes as unknown, never 0.
    struct BuildCensusBytes
    {
        std::string at; // the census' own "at" (ISO-8601 UTC), "" when it was never refreshed
        std::unordered_map<std::string, std::uint64_t> bytes_by_path;
    };
    [[nodiscard]] std::optional<BuildCensusBytes> read_build_census_bytes();
    [[nodiscard]] std::string census_path_key(const std::filesystem::path& path);
} // namespace kaarne::Orchestrator
