// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// The review store over the v101
// `review` table: one row per verdict on a goal (release), a stage, or a
// task. Every verdict is kept; the read reports the newest verdict per
// reviewer (a reviewer who approved and later requested changes counts as
// requesting changes). A release/stage approval counts only from a
// Maintainer-or-above principal -- the same rule Server::enforce_role
// applies to `work answer` (principal.is_admin, or highest_role >=
// Maintainer); a Verifier's gate attestation is the agent review on a task
// (attestation_id).

#include "kaarne/Error.hpp"
#include "kaarne/Storage/Database.hpp"

#include <cstdint>
#include <expected>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace kaarne::Storage
{
    struct ReviewRow
    {
        std::string review_id;
        std::string subject_kind; // goal | stage | task
        std::string subject_id;
        std::int64_t reviewer_id = 0;
        std::string session_id;     // "" = none
        std::string verdict;        // approve | request_changes
        std::string note;           // "" = none
        std::string attestation_id; // "" = none
        std::string created_at;
    };

    struct ReviewDraft
    {
        std::string subject_kind; // goal | stage | task
        std::string subject_id;
        std::int64_t reviewer_id = 0; // a real principal (review.reviewer_id is NOT NULL)
        std::string session_id;       // "" = stored NULL
        std::string verdict;          // approve | request_changes
        std::string note;             // "" = stored NULL
        std::string attestation_id;   // "" = stored NULL
    };

    // Inserts one verdict row and returns its review_id. Refused for an
    // unknown subject kind, a subject id that names no row of that kind,
    // an unknown verdict, or a reviewer id that names no principal.
    [[nodiscard]] std::expected<std::string, Error> add_review(Database& db, const ReviewDraft& draft);

    // Every verdict on one subject, newest first.
    [[nodiscard]] std::expected<std::vector<ReviewRow>, Error> list_reviews(
        Database& db, std::string_view subject_kind, std::string_view subject_id);

    // The read shape: the newest verdict per reviewer (newest first), and
    // how many of those are approvals / change requests.
    struct ReviewSummary
    {
        std::int64_t approvals = 0;
        std::int64_t requests = 0;
        std::vector<ReviewRow> newest_per_reviewer;
    };
    [[nodiscard]] std::expected<ReviewSummary, Error> summarize_reviews(
        Database& db, std::string_view subject_kind, std::string_view subject_id);

    // True when the principal may approve a release or a stage:
    // is_admin, or a Maintainer membership in any workspace -- the rule
    // Server::enforce_role applies to Maintainer-gated tool actions.
    [[nodiscard]] std::expected<bool, Error> principal_is_maintainer(Database& db, std::int64_t principal_id);

    // The newest approval on the subject whose reviewer's own newest
    // verdict is still `approve` and who is Maintainer-or-above; nullopt
    // when there is none. What the stage-pass and release-reach checks
    // require, and what a stage's {approved, by, at} reads.
    [[nodiscard]] std::expected<std::optional<ReviewRow>, Error> find_maintainer_approval(
        Database& db, std::string_view subject_kind, std::string_view subject_id);

    // Moved from Mcp/ApiRoutes.cpp
    // (recent_task_reviews_for_goal): the newest `limit` task-subject
    // verdicts on tasks resolving to `goal_id` (task goal override, else the
    // plan's), newest first (created_at, then insertion order).
    [[nodiscard]] std::expected<std::vector<ReviewRow>, Error> list_recent_task_reviews_for_goal(
        Database& db, std::string_view goal_id, std::int64_t limit);
} // namespace kaarne::Storage
