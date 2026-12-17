// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// The agent declares a task's deliverables; the daemon checks each path and lists what it detected but the agent did
// not declare. The candidates of a task: a path a session linked to the task WROTE (a Write / Edit / MultiEdit / NotebookEdit call, or a Codex
// fileChange -- agent_session_touched_file.written = 1; a Read never counts), that still exists, that lies
// outside that session's own worktree or inside a repo that is not the worktree's own git top level (a nested
// .git below the worktree root), and that is not declared (not a listed row of the task, nor inside a declared
// folder); plus the task's evidence folder (<build root>/evidence/<task id>) when it exists. A candidate is a
// hint, never a deliverable: the board's Add (POST /api/work/tasks/:id/deliverables, accept) is what declares it.
//
// Two kinds of function, never mixed (as Mcp/TaskDeliverables.hpp): load_candidate_input reads the database
// (dispatch_mutex_ held, or on the write queue / snapshot reader); everything else touches only the filesystem and
// must run with the dispatch lock RELEASED.

#include "kaarne/Error.hpp"
#include "kaarne/Mcp/TaskDeliverables.hpp"
#include "kaarne/Storage/Database.hpp"

#include <nlohmann/json.hpp>

#include <cstdint>
#include <expected>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace kaarne::Mcp
{
    // At most this many sessions are read for one task, and this many candidates listed (`total` says how many were found).
    inline constexpr std::size_t kCandidateSessionsMax = 50;
    inline constexpr std::size_t kCandidatesMax = 200;
    // Candidates a done report names.
    inline constexpr std::size_t kCandidateWarningNames = 10;

    struct CandidateSession
    {
        std::string session_id;
        std::string working_dir;           // "" = unrecorded: every written path counts as outside
        std::vector<std::string> written;  // as the transcript named them
    };

    struct CandidateInput
    {
        std::string task_id;
        std::vector<CandidateSession> sessions;
        DeliverableSnapshot declared; // the task's listed deliverables and the repo roots
    };

    // Database only. The sessions linked to the task (work_link spawned / worked_in), their working dirs and written
    // paths, and the task's deliverables.
    [[nodiscard]] std::expected<CandidateInput, Error> load_candidate_input(Storage::Database& db, std::string_view task_id);

    struct DeliverableCandidate
    {
        std::string path;                  // absolute, canonical, '/' separated
        std::string kind;                  // "file" | "folder"
        std::string reason;                // "outside_worktree" | "other_repo" | "evidence"
        std::vector<std::string> sessions; // the sessions that wrote it (none for the evidence folder)
        std::optional<std::int64_t> size_bytes;
        std::optional<std::int64_t> entry_count;
        std::optional<std::int64_t> modified_ns;
    };

    struct DeliverableCandidates
    {
        std::vector<DeliverableCandidate> items; // at most `limit`
        std::size_t total = 0;                   // found, before the cut
    };

    // Filesystem only.
    [[nodiscard]] DeliverableCandidates find_deliverable_candidates(const CandidateInput& input, std::size_t limit = kCandidatesMax);

    // {taskId, candidates:[{path, kind, reason, sessions[], bytes?, entries?, modifiedAt? }], total}.
    [[nodiscard]] nlohmann::json deliverable_candidates_json(std::string_view task_id, const DeliverableCandidates& candidates);

    // "" when there is none; else one line naming up to kCandidateWarningNames of them.
    [[nodiscard]] std::string deliverable_candidates_warning(const DeliverableCandidates& candidates);

    // The task a session was spawned for (work_link task --spawned--> session), "" for an ad-hoc session.
    [[nodiscard]] std::expected<std::string, Error> origin_task_of_session(Storage::Database& db, std::string_view session_id);
} // namespace kaarne::Mcp
