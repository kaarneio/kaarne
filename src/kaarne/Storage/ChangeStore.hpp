// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// The change store over the
// v101 `change` table: the thin record born at two existing write sites:
// a green attestation upserts it 'gated', the guarded ff-only
// merge marks it 'landed'. This store only reads and writes rows; it never
// decides when a change is born.
//
// Resolution: a change's goal is its task's goal_id override, else
// the task's plan's goal_id. Its stage is the task's stage_id override, else
// the plan's stage_id -- the plan's default stage is inherited only while
// the task still resolves to the plan's own goal (a task split to another
// goal cannot carry a stage of the plan's goal). The same rule the stage
// gate math uses (WorkStore compute_work_membership).

#include "kaarne/Error.hpp"
#include "kaarne/Storage/Database.hpp"

#include <array>
#include <cstdint>
#include <expected>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace kaarne::Storage
{
    struct ChangeRow
    {
        std::string change_id;
        std::string task_id; // "" = none
        std::string session_id;
        std::optional<std::int64_t> repo_id;
        std::string branch;         // "" = unknown
        std::string base_sha;       // "" = unknown
        std::string head_sha;
        std::string attestation_id; // "" = none
        std::string merged_tip;     // "" = not landed
        std::string status;         // gated | landed
        std::string created_at;
        std::string landed_at; // "" = not landed
        // The flow engine's record. "" = the
        // engine never touched the row. Written only by set_change_flow_state.
        std::string flow_step;        // implement | verify | lane_merge | sweep | merge | landed | ""
        std::string flow_step_at;     // when flow_step last changed (ISO-8601 UTC), "" = never
        std::string flow_exception;   // the open exception / would-advance key + sentence, "" = none
        std::string flow_ok_sent_sha; // the lane tip an "OK to merge" was sent for, "" = none
    };

    struct ChangeGatedDraft
    {
        std::string session_id;     // required
        std::string head_sha;       // required, 40 hex
        std::string base_sha;       // "" = unknown
        std::string attestation_id; // "" = none
        std::string task_id;        // "" = none
        std::optional<std::int64_t> repo_id;
        std::string branch; // "" = unknown
    };

    // Idempotent on (head_sha, session_id): a second call for the same pair
    // updates the row in place (non-empty fields win over stored ones) and
    // returns the same change_id. A row already 'landed' stays landed.
    [[nodiscard]] std::expected<std::string, Error> upsert_gated_change(Database& db, const ChangeGatedDraft& draft);

    // Flips the (head_sha, session_id) row to 'landed', stamping merged_tip
    // and landed_at. Returns the change_id, or nullopt when no such row
    // exists (the caller decides whether that matters). Landing an already
    // landed row is a no-op that returns its id (the first landing's
    // merged_tip/landed_at are kept).
    [[nodiscard]] std::expected<std::optional<std::string>, Error> mark_change_landed(
        Database& db, std::string_view head_sha, std::string_view session_id, std::string_view merged_tip);

    [[nodiscard]] std::expected<std::optional<ChangeRow>, Error> get_change(Database& db, std::string_view change_id);

    // ---- The flow engine's columns ----
    //
    // The six step names, in flow order; the v136 CHECK
    // carries the same list.
    inline constexpr std::array<std::string_view, 6> kChangeFlowSteps = {"implement", "verify", "lane_merge", "sweep", "merge", "landed"};
    [[nodiscard]] bool is_change_flow_step(std::string_view step);

    // Sparse (nullopt = leave the column as it is; "" = set it NULL). When `step`
    // is given and differs from the stored one, flow_step_at is stamped: with
    // `step_at` when given (an ISO-8601 UTC text, a test's clock), else now.
    // Refuses an unknown step and an ok_sent_sha that is not 40-hex. Returns
    // false when no row has that id. Never touches status, merged_tip or any
    // other column: the flow engine records, the attestation and the merge decide.
    struct ChangeFlowUpdate
    {
        std::optional<std::string> step;
        std::optional<std::string> exception;
        std::optional<std::string> ok_sent_sha;
        std::string step_at; // "" = now
    };
    [[nodiscard]] std::expected<bool, Error> set_change_flow_state(Database& db, std::string_view change_id, const ChangeFlowUpdate& update);

    // The rows the flow engine looks at: a task is set and the flow is not over
    // (flow_step IS NULL or not 'landed'), newest first, at most `limit`.
    [[nodiscard]] std::expected<std::vector<ChangeRow>, Error> list_flow_candidate_changes(Database& db, std::int64_t limit);

    // Newest first (created_at, then insertion order) for every list below.
    [[nodiscard]] std::expected<std::vector<ChangeRow>, Error> list_changes_by_task(Database& db, std::string_view task_id);
    [[nodiscard]] std::expected<std::vector<ChangeRow>, Error> list_changes_by_goal(Database& db, std::string_view goal_id);
    [[nodiscard]] std::expected<std::vector<ChangeRow>, Error> list_changes_by_stage(Database& db, std::string_view stage_id);

    struct ChangeCounts
    {
        std::int64_t gated = 0;
        std::int64_t landed = 0;
    };
    [[nodiscard]] std::expected<ChangeCounts, Error> count_changes_by_goal(Database& db, std::string_view goal_id);

    // ---- Joined change reads ----
    //
    // One change row joined with its task / plan / resolved goal + stage
    // titles and its attestation's one-liner fields, as the `work` tool
    // (read_tool_change_rows) and GET /api/changes (read_api_change_rows)
    // read it. The API read also fills goal_tag and workspace_id.
    struct ChangeReadFilter
    {
        std::string change_id;
        std::string goal_id;
        std::string stage_id;
        std::string plan_id;
        std::string status;
        std::optional<std::int64_t> workspace_id;
    };

    struct ChangeReadRow
    {
        std::string change_id;
        std::string task_id; // "" = none
        std::string session_id;
        std::string branch;
        std::string base_sha;
        std::string head_sha;
        std::string attestation_id; // "" = none
        std::string merged_tip;
        std::string status;
        std::string created_at;
        std::string landed_at;
        std::string task_title;
        std::string plan_id;
        std::string plan_title;
        std::string goal_id;
        std::string goal_title;
        std::string goal_tag; // API read only
        std::string stage_id;
        std::string stage_title;
        std::string attestation_scope;
        std::int64_t attestation_cases_total = -1;
        std::string attestation_created_at;
        std::string build_job_id;
        std::int64_t workspace_id = 0; // API read only
    };

    // Newest first (created_at DESC, rowid DESC), LIMIT/OFFSET bound last;
    // `total` (when non-null) receives the filtered COUNT(*) first.
    [[nodiscard]] std::expected<std::vector<ChangeReadRow>, Error> read_tool_change_rows(
        Database& db, const ChangeReadFilter& filter, std::int64_t limit, std::int64_t offset, std::int64_t* total = nullptr);
    [[nodiscard]] std::expected<std::vector<ChangeReadRow>, Error> read_api_change_rows(
        Database& db, const ChangeReadFilter& filter, std::int64_t limit, std::int64_t offset, std::int64_t* total);

    // The `work` review gate's fallback: does a change join this task, this
    // attestation and this session? false on any read failure, as before.
    [[nodiscard]] bool change_joins_attestation(
        Database& db, std::string_view task_id, std::string_view attestation_id, std::string_view session_id);
} // namespace kaarne::Storage
