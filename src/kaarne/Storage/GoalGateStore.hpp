// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// The gate store over the
// v101 `goal_gate` table. ONE table, two scopes: stage_id empty = a release
// gate, stage_id set = a gate of that stage. The stage gates roll up into the
// release gate through a 'stage passed' row per stage that is SYNTHESIZED on
// read (WorkStore's GoalOverview::stage_passed), never stored.
//
// Computed kinds carry only title/ordinal in their row; their state is
// evaluated on every read and inside every transition that depends on it:
//   members_done          both scopes -- the reached-refusal rule (open
//                         unsplit member plans, open tasks in a split plan's
//                         subset) over the goal's members or the stage's plans
//   questions_closed      both scopes -- no question 'open' on those plans
//   last_landed_attested  stage only  -- the newest landed change resolving to
//                         the stage carries an attestation_id (no landed
//                         change yet -> unknown)
//   tip_attested_full     release only -- a scope='full' gate attestation (any
//   tip_attested_web      release only    session) exists for the tip sha the
//                         CALLER passes; Storage stays git-free, so no tip ->
//                         unknown with the reason, never an error
//   manual                both scopes -- ticked by a person (ticked_at set;
//                         ticked_by NULL = the operator, WorkProvenance's
//                         convention)
// States: green | red | unknown for computed kinds, ticked | unticked for
// manual. A gate PASSES only when green or ticked.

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
    struct GoalGateRow
    {
        std::string gate_id;
        std::string goal_id;
        std::string stage_id; // "" = a release gate
        std::string kind;
        std::string title;
        std::optional<std::int64_t> ordinal;
        std::optional<std::int64_t> ticked_by;
        std::string ticked_at; // "" = not ticked
        std::string note;
        std::string created_at;
    };

    // One gate as evaluated now.
    struct GoalGateState
    {
        std::string gate_id;
        std::string kind;
        std::string title;
        std::string state; // green | red | ticked | unticked | unknown
        std::string detail;
    };

    [[nodiscard]] bool gate_state_passes(std::string_view state);

    // The member facts a members_done / questions_closed gate computes over
    // -- one goal's (release scope) or one stage's member plans, with the
    // split-plan subset math (WorkStore compute_work_membership).
    struct WorkScopeMembers
    {
        std::int64_t plan_total = 0;
        std::int64_t plan_done = 0;
        std::int64_t open_count = 0;          // plans still open in this scope
        std::vector<std::string> plan_ids;    // every plan counted in this scope
        std::vector<std::string> open_titles; // the first 5 open plans' titles
    };

    // Inserts the computed rows a scope is born with (INSERT OR IGNORE, so a
    // row that exists is kept): release -> members_done, questions_closed,
    // tip_attested_full, tip_attested_web; stage -> members_done,
    // questions_closed, last_landed_attested. Opens NO transaction of its own
    // -- create_goal / create_goal_stage call it inside theirs.
    [[nodiscard]] std::expected<void, Error> ensure_computed_gate_rows(
        Database& db, std::string_view goal_id, std::string_view stage_id);

    // Every goal_gate row of one stage (computed
    // and manual alike — delete_goal_stage refuses a stage with a manual gate
    // before it calls this). An empty stage_id is refused (it would read as
    // the release scope). Opens NO transaction of its own.
    [[nodiscard]] std::expected<void, Error> delete_stage_gate_rows(Database& db, std::string_view stage_id);

    // The rows of one scope (stage_id "" = the release rows), ordinal order
    // with nulls last, then created order.
    [[nodiscard]] std::expected<std::vector<GoalGateRow>, Error> list_goal_gates(
        Database& db, std::string_view goal_id, std::string_view stage_id);

    [[nodiscard]] std::expected<std::optional<GoalGateRow>, Error> get_goal_gate(Database& db, std::string_view gate_id);

    // Adds one gate row and returns its id. Refused: an unknown kind; a
    // stage that is not the goal's; tip_attested_* on a stage;
    // last_landed_attested on the release; a second row of a computed kind
    // in the same scope (one per kind per scope -- the schema's unique
    // index); an empty title.
    [[nodiscard]] std::expected<std::string, Error> add_goal_gate(
        Database& db, std::string_view goal_id, std::string_view stage_id, std::string_view kind, std::string_view title,
        std::optional<std::int64_t> ordinal);

    // Manual gates only (a computed gate has no tick). tick stamps
    // ticked_at/ticked_by and stores `note` when given; untick clears
    // ticked_at/ticked_by (the note is replaced when given).
    [[nodiscard]] std::expected<void, Error> tick_goal_gate(
        Database& db, std::string_view gate_id, std::optional<std::int64_t> ticked_by, std::string_view note);
    [[nodiscard]] std::expected<void, Error> untick_goal_gate(Database& db, std::string_view gate_id, std::string_view note);

    // Every release-scope row of the goal, evaluated. `tip_sha` empty =
    // none passed (the tip gates read 'unknown'). The second overload takes
    // the goal's member facts precomputed (list_goals computes them once
    // per workspace).
    [[nodiscard]] std::expected<std::vector<GoalGateState>, Error> compute_release_gates(
        Database& db, std::string_view goal_id, std::string_view tip_sha);
    [[nodiscard]] std::expected<std::vector<GoalGateState>, Error> compute_release_gates(
        Database& db, std::string_view goal_id, std::string_view tip_sha, const WorkScopeMembers& members);

    // Every row of the stage, evaluated.
    [[nodiscard]] std::expected<std::vector<GoalGateState>, Error> compute_stage_gates(Database& db, std::string_view stage_id);
    [[nodiscard]] std::expected<std::vector<GoalGateState>, Error> compute_stage_gates(
        Database& db, std::string_view stage_id, const WorkScopeMembers& members);
} // namespace kaarne::Storage
