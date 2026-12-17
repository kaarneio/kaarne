// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Storage/GoalGateStore.hpp"

#include "kaarne/Storage/ChangeStore.hpp"
#include "kaarne/Storage/GateAttestationStore.hpp"
#include "kaarne/Storage/Statement.hpp"
#include "kaarne/Storage/WorkStore.hpp"

#include <array>
#include <initializer_list>
#include <variant>

namespace kaarne::Storage
{
    namespace
    {
        using Bindable = std::variant<std::monostate, std::string_view, std::int64_t>;

        [[nodiscard]] Bindable text_or_null(std::string_view value)
        {
            if (value.empty())
            {
                return std::monostate{};
            }
            return value;
        }

        [[nodiscard]] std::expected<void, Error> bind_values(Statement& stmt, std::initializer_list<Bindable> values)
        {
            int index = 1;
            for (const auto& value : values)
            {
                std::expected<void, Error> r;
                if (std::holds_alternative<std::monostate>(value))
                {
                    r = stmt.bind_null(index);
                }
                else if (const auto* text = std::get_if<std::string_view>(&value))
                {
                    r = stmt.bind(index, *text);
                }
                else
                {
                    r = stmt.bind(index, std::get<std::int64_t>(value));
                }
                if (!r)
                {
                    return r;
                }
                ++index;
            }
            return {};
        }

        struct ComputedKind
        {
            std::string_view kind;
            std::string_view title;
            std::int64_t ordinal;
        };

        // The same titles/ordinals the v101 backfill writes (Schema.cpp
        // kGoalGateBackfillSql), so a backfilled goal and a new one read alike.
        constexpr std::array<ComputedKind, 4> kReleaseKinds{{
            {"members_done", "Every member done", 1},
            {"questions_closed", "No open questions", 2},
            {"tip_attested_full", "Tip attested (full suite)", 3},
            {"tip_attested_web", "Tip attested (web suite)", 4},
        }};
        constexpr std::array<ComputedKind, 3> kStageKinds{{
            {"members_done", "Every member done", 1},
            {"questions_closed", "No open questions", 2},
            {"last_landed_attested", "Last landed change attested", 3},
        }};

        [[nodiscard]] bool is_known_kind(std::string_view kind)
        {
            return kind == "members_done" || kind == "questions_closed" || kind == "tip_attested_full" || kind == "tip_attested_web" ||
                kind == "last_landed_attested" || kind == "manual";
        }

        constexpr std::string_view kSelect =
            "SELECT gate_id, goal_id, COALESCE(stage_id, ''), kind, title, ordinal, ticked_by, COALESCE(ticked_at, ''), "
            "COALESCE(note, ''), created_at FROM goal_gate ";

        [[nodiscard]] std::expected<std::vector<GoalGateRow>, Error> collect(Statement& stmt)
        {
            std::vector<GoalGateRow> out;
            while (true)
            {
                auto row = stmt.step();
                if (!row)
                {
                    return std::unexpected(row.error());
                }
                if (!*row)
                {
                    break;
                }
                GoalGateRow gate{
                    .gate_id = stmt.column_text(0),
                    .goal_id = stmt.column_text(1),
                    .stage_id = stmt.column_text(2),
                    .kind = stmt.column_text(3),
                    .title = stmt.column_text(4),
                    .ordinal = std::nullopt,
                    .ticked_by = std::nullopt,
                    .ticked_at = stmt.column_text(7),
                    .note = stmt.column_text(8),
                    .created_at = stmt.column_text(9),
                };
                if (!stmt.column_is_null(5))
                {
                    gate.ordinal = stmt.column_int64(5);
                }
                if (!stmt.column_is_null(6))
                {
                    gate.ticked_by = stmt.column_int64(6);
                }
                out.push_back(std::move(gate));
            }
            return out;
        }

        [[nodiscard]] std::string join_titles(const std::vector<std::string>& titles, std::int64_t total)
        {
            std::string out;
            for (const auto& title : titles)
            {
                out += (out.empty() ? "" : "; ") + title;
            }
            if (total > static_cast<std::int64_t>(titles.size()))
            {
                out += " (+" + std::to_string(total - static_cast<std::int64_t>(titles.size())) + " more)";
            }
            return out;
        }

        [[nodiscard]] GoalGateState manual_state(const GoalGateRow& row)
        {
            GoalGateState state{.gate_id = row.gate_id, .kind = row.kind, .title = row.title};
            if (row.ticked_at.empty())
            {
                state.state = "unticked";
                state.detail = "not ticked yet";
            }
            else
            {
                state.state = "ticked";
                state.detail = "ticked " + row.ticked_at + (row.ticked_by ? " by principal " + std::to_string(*row.ticked_by) : " by the operator");
                if (!row.note.empty())
                {
                    state.detail += " — " + row.note;
                }
            }
            return state;
        }

        [[nodiscard]] GoalGateState members_state(const GoalGateRow& row, const WorkScopeMembers& members)
        {
            GoalGateState state{.gate_id = row.gate_id, .kind = row.kind, .title = row.title};
            if (members.open_count == 0)
            {
                state.state = "green";
                state.detail = std::to_string(members.plan_done) + "/" + std::to_string(members.plan_total) + " member plan(s) done, none open";
            }
            else
            {
                state.state = "red";
                state.detail = std::to_string(members.open_count) + " member plan(s) open: " + join_titles(members.open_titles, members.open_count);
            }
            return state;
        }

        [[nodiscard]] std::expected<GoalGateState, Error> questions_state(Database& db, const GoalGateRow& row, const WorkScopeMembers& members)
        {
            GoalGateState state{.gate_id = row.gate_id, .kind = row.kind, .title = row.title};
            std::vector<std::string> titles;
            std::int64_t open = 0;
            auto stmt = Statement::create(db, "SELECT title FROM question WHERE plan_id = ? AND status = 'open' ORDER BY ordinal, created_at");
            if (!stmt)
            {
                return std::unexpected(stmt.error());
            }
            for (const auto& plan_id : members.plan_ids)
            {
                if (auto r = stmt->reset(); !r)
                {
                    return std::unexpected(r.error());
                }
                if (auto r = stmt->bind(1, plan_id); !r)
                {
                    return std::unexpected(r.error());
                }
                while (true)
                {
                    auto next = stmt->step();
                    if (!next)
                    {
                        return std::unexpected(next.error());
                    }
                    if (!*next)
                    {
                        break;
                    }
                    ++open;
                    if (titles.size() < 5)
                    {
                        titles.push_back(stmt->column_text(0));
                    }
                }
            }
            if (open == 0)
            {
                state.state = "green";
                state.detail = "no open question on " + std::to_string(members.plan_ids.size()) + " member plan(s)";
            }
            else
            {
                state.state = "red";
                state.detail = std::to_string(open) + " open question(s): " + join_titles(titles, open);
            }
            return state;
        }

        [[nodiscard]] std::expected<GoalGateState, Error> tip_state(Database& db, const GoalGateRow& row, std::string_view tip_sha)
        {
            GoalGateState state{.gate_id = row.gate_id, .kind = row.kind, .title = row.title};
            const std::string_view scope = row.kind == "tip_attested_web" ? "web" : "full";
            if (tip_sha.empty())
            {
                state.state = "unknown";
                state.detail = "no tip sha passed — the caller resolves the primary tip and passes it in";
                return state;
            }
            auto attestations = list_gate_attestations_for_commit(db, tip_sha);
            if (!attestations)
            {
                return std::unexpected(attestations.error());
            }
            for (const auto& attestation : *attestations) // newest first
            {
                if (attestation.scope == scope)
                {
                    state.state = "green";
                    state.detail = std::string(scope) + " attestation " + attestation.attestation_id + " (session " + attestation.session_id +
                        ") on " + attestation.commit_sha;
                    return state;
                }
            }
            state.state = "red";
            state.detail = "no " + std::string(scope) + " gate attestation for tip " + std::string(tip_sha);
            return state;
        }

        [[nodiscard]] std::expected<GoalGateState, Error> last_landed_state(Database& db, const GoalGateRow& row, std::string_view stage_id)
        {
            GoalGateState state{.gate_id = row.gate_id, .kind = row.kind, .title = row.title};
            auto changes = list_changes_by_stage(db, stage_id);
            if (!changes)
            {
                return std::unexpected(changes.error());
            }
            const ChangeRow* newest = nullptr;
            for (const auto& change : *changes)
            {
                if (change.status == "landed" && (newest == nullptr || change.landed_at > newest->landed_at))
                {
                    newest = &change;
                }
            }
            if (newest == nullptr)
            {
                // Nothing landed means nothing unattested: a stage whose plans shipped before `change` rows
                // existed must still be able to pass. The first landed change switches
                // the newest-landed rule on below.
                state.state = "green";
                state.detail = "no landed change in this stage — nothing to attest";
            }
            else if (newest->attestation_id.empty())
            {
                state.state = "red";
                state.detail = "newest landed change " + newest->change_id + " (" + newest->head_sha + ") carries no gate attestation";
            }
            else
            {
                state.state = "green";
                state.detail = "newest landed change " + newest->change_id + " attested by " + newest->attestation_id;
            }
            return state;
        }

        [[nodiscard]] GoalGateState wrong_scope_state(const GoalGateRow& row, std::string_view why)
        {
            return GoalGateState{.gate_id = row.gate_id, .kind = row.kind, .title = row.title, .state = "unknown", .detail = std::string(why)};
        }

        [[nodiscard]] std::expected<std::string, Error> stage_goal_id(Database& db, std::string_view stage_id)
        {
            auto stmt = Statement::create(db, "SELECT goal_id FROM goal_stage WHERE stage_id = ?");
            if (!stmt)
            {
                return std::unexpected(stmt.error());
            }
            if (auto r = stmt->bind(1, stage_id); !r)
            {
                return std::unexpected(r.error());
            }
            auto row = stmt->step();
            if (!row)
            {
                return std::unexpected(row.error());
            }
            if (!*row)
            {
                return std::unexpected(Error{.code = 0, .message = "gate: no stage with id `" + std::string(stage_id) + "`"});
            }
            return stmt->column_text(0);
        }
    } // namespace

    bool gate_state_passes(std::string_view state)
    {
        return state == "green" || state == "ticked";
    }

    std::expected<void, Error> ensure_computed_gate_rows(Database& db, std::string_view goal_id, std::string_view stage_id)
    {
        auto insert = Statement::create(
            db, "INSERT INTO goal_gate (goal_id, stage_id, kind, title, ordinal) VALUES (?, ?, ?, ?, ?) ON CONFLICT DO NOTHING");
        if (!insert)
        {
            return std::unexpected(insert.error());
        }
        const auto run = [&](const ComputedKind& kind) -> std::expected<void, Error> {
            if (auto r = insert->reset(); !r)
            {
                return r;
            }
            if (auto r = bind_values(*insert, {goal_id, text_or_null(stage_id), kind.kind, kind.title, kind.ordinal}); !r)
            {
                return r;
            }
            if (auto r = insert->step(); !r)
            {
                return std::unexpected(r.error());
            }
            return {};
        };
        if (stage_id.empty())
        {
            for (const auto& kind : kReleaseKinds)
            {
                if (auto r = run(kind); !r)
                {
                    return r;
                }
            }
        }
        else
        {
            for (const auto& kind : kStageKinds)
            {
                if (auto r = run(kind); !r)
                {
                    return r;
                }
            }
        }
        return {};
    }

    std::expected<void, Error> delete_stage_gate_rows(Database& db, std::string_view stage_id)
    {
        if (stage_id.empty())
        {
            // An empty id would mean "the release rows" everywhere else in
            // this store — never delete those through a stage path.
            return std::unexpected(Error{.code = 0, .message = "delete_stage_gate_rows: a stage id is required"});
        }
        auto stmt = Statement::create(db, "DELETE FROM goal_gate WHERE stage_id = ?");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = stmt->bind(1, stage_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = stmt->step(); !r)
        {
            return std::unexpected(r.error());
        }
        return {};
    }

    std::expected<std::vector<GoalGateRow>, Error> list_goal_gates(Database& db, std::string_view goal_id, std::string_view stage_id)
    {
        auto stmt = Statement::create(
            db, std::string(kSelect) +
                (stage_id.empty() ? "WHERE goal_id = ? AND stage_id IS NULL " : "WHERE goal_id = ? AND stage_id = ? ") +
                "ORDER BY (ordinal IS NULL), ordinal, created_at, {SEQ}");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = stmt->bind(1, goal_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (!stage_id.empty())
        {
            if (auto r = stmt->bind(2, stage_id); !r)
            {
                return std::unexpected(r.error());
            }
        }
        return collect(*stmt);
    }

    std::expected<std::optional<GoalGateRow>, Error> get_goal_gate(Database& db, std::string_view gate_id)
    {
        auto stmt = Statement::create(db, std::string(kSelect) + "WHERE gate_id = ?");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = stmt->bind(1, gate_id); !r)
        {
            return std::unexpected(r.error());
        }
        auto rows = collect(*stmt);
        if (!rows)
        {
            return std::unexpected(rows.error());
        }
        if (rows->empty())
        {
            return std::optional<GoalGateRow>{};
        }
        return std::optional<GoalGateRow>{std::move(rows->front())};
    }

    std::expected<std::string, Error> add_goal_gate(
        Database& db, std::string_view goal_id, std::string_view stage_id, std::string_view kind, std::string_view title,
        std::optional<std::int64_t> ordinal)
    {
        if (!is_known_kind(kind))
        {
            return std::unexpected(Error{.code = 0, .message = "gate: unknown kind '" + std::string(kind) + "'"});
        }
        if (title.empty())
        {
            return std::unexpected(Error{.code = 0, .message = "gate: a gate needs a title"});
        }
        if (!stage_id.empty() && (kind == "tip_attested_full" || kind == "tip_attested_web"))
        {
            return std::unexpected(Error{
                .code = 0, .message = "gate: " + std::string(kind) + " is a release gate — a stage gates its own landed changes (last_landed_attested)"});
        }
        if (stage_id.empty() && kind == "last_landed_attested")
        {
            return std::unexpected(Error{
                .code = 0, .message = "gate: last_landed_attested is a stage gate — the release gates its tip (tip_attested_full/web)"});
        }
        auto goal = Statement::create(db, "SELECT 1 FROM goal WHERE goal_id = ?");
        if (!goal)
        {
            return std::unexpected(goal.error());
        }
        if (auto r = goal->bind(1, goal_id); !r)
        {
            return std::unexpected(r.error());
        }
        auto goal_row = goal->step();
        if (!goal_row)
        {
            return std::unexpected(goal_row.error());
        }
        if (!*goal_row)
        {
            return std::unexpected(Error{.code = 0, .message = "gate: no goal with id `" + std::string(goal_id) + "`"});
        }
        if (!stage_id.empty())
        {
            auto owner = stage_goal_id(db, stage_id);
            if (!owner)
            {
                return std::unexpected(owner.error());
            }
            if (*owner != goal_id)
            {
                return std::unexpected(Error{
                    .code = 0, .message = "gate: stage `" + std::string(stage_id) + "` belongs to a different goal"});
            }
        }
        if (kind != "manual")
        {
            auto existing = list_goal_gates(db, goal_id, stage_id);
            if (!existing)
            {
                return std::unexpected(existing.error());
            }
            for (const auto& row : *existing)
            {
                if (row.kind == kind)
                {
                    return std::unexpected(Error{
                        .code = 0, .message = "gate: this " + std::string(stage_id.empty() ? "release" : "stage") + " already has its " +
                            std::string(kind) + " gate (" + row.gate_id + ") — one per kind per scope"});
                }
            }
        }
        auto insert = Statement::create(
            db, "INSERT INTO goal_gate (goal_id, stage_id, kind, title, ordinal) VALUES (?, ?, ?, ?, ?) RETURNING gate_id");
        if (!insert)
        {
            return std::unexpected(insert.error());
        }
        Bindable ordinal_value = std::monostate{};
        if (ordinal)
        {
            ordinal_value = *ordinal;
        }
        if (auto r = bind_values(*insert, {goal_id, text_or_null(stage_id), kind, title, ordinal_value}); !r)
        {
            return std::unexpected(r.error());
        }
        auto row = insert->step();
        if (!row)
        {
            return std::unexpected(row.error());
        }
        std::string gate_id = insert->column_text(0);
        if (auto done = insert->step(); !done)
        {
            return std::unexpected(done.error());
        }
        return gate_id;
    }

    std::expected<void, Error> tick_goal_gate(Database& db, std::string_view gate_id, std::optional<std::int64_t> ticked_by, std::string_view note)
    {
        auto gate = get_goal_gate(db, gate_id);
        if (!gate)
        {
            return std::unexpected(gate.error());
        }
        if (!*gate)
        {
            return std::unexpected(Error{.code = 0, .message = "gate: no gate with id `" + std::string(gate_id) + "`"});
        }
        if ((*gate)->kind != "manual")
        {
            return std::unexpected(Error{
                .code = 0, .message = "gate: " + (*gate)->kind + " is computed on read — only a manual gate is ticked"});
        }
        auto stmt = Statement::create(
            db, "UPDATE goal_gate SET ticked_by = ?, ticked_at = {NOW}, note = COALESCE(?, note) WHERE gate_id = ?");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        Bindable by = std::monostate{};
        if (ticked_by)
        {
            by = *ticked_by;
        }
        if (auto r = bind_values(*stmt, {by, text_or_null(note), gate_id}); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = stmt->step(); !r)
        {
            return std::unexpected(r.error());
        }
        return {};
    }

    std::expected<void, Error> untick_goal_gate(Database& db, std::string_view gate_id, std::string_view note)
    {
        auto gate = get_goal_gate(db, gate_id);
        if (!gate)
        {
            return std::unexpected(gate.error());
        }
        if (!*gate)
        {
            return std::unexpected(Error{.code = 0, .message = "gate: no gate with id `" + std::string(gate_id) + "`"});
        }
        if ((*gate)->kind != "manual")
        {
            return std::unexpected(Error{
                .code = 0, .message = "gate: " + (*gate)->kind + " is computed on read — only a manual gate is unticked"});
        }
        auto stmt = Statement::create(
            db, "UPDATE goal_gate SET ticked_by = NULL, ticked_at = NULL, note = COALESCE(?, note) WHERE gate_id = ?");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = bind_values(*stmt, {text_or_null(note), gate_id}); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = stmt->step(); !r)
        {
            return std::unexpected(r.error());
        }
        return {};
    }

    std::expected<std::vector<GoalGateState>, Error> compute_release_gates(Database& db, std::string_view goal_id, std::string_view tip_sha)
    {
        auto members = goal_members(db, goal_id);
        if (!members)
        {
            return std::unexpected(members.error());
        }
        return compute_release_gates(db, goal_id, tip_sha, *members);
    }

    std::expected<std::vector<GoalGateState>, Error> compute_release_gates(
        Database& db, std::string_view goal_id, std::string_view tip_sha, const WorkScopeMembers& members)
    {
        auto rows = list_goal_gates(db, goal_id, "");
        if (!rows)
        {
            return std::unexpected(rows.error());
        }
        std::vector<GoalGateState> out;
        for (const auto& row : *rows)
        {
            if (row.kind == "manual")
            {
                out.push_back(manual_state(row));
            }
            else if (row.kind == "members_done")
            {
                out.push_back(members_state(row, members));
            }
            else if (row.kind == "questions_closed")
            {
                auto state = questions_state(db, row, members);
                if (!state)
                {
                    return std::unexpected(state.error());
                }
                out.push_back(std::move(*state));
            }
            else if (row.kind == "tip_attested_full" || row.kind == "tip_attested_web")
            {
                auto state = tip_state(db, row, tip_sha);
                if (!state)
                {
                    return std::unexpected(state.error());
                }
                out.push_back(std::move(*state));
            }
            else
            {
                out.push_back(wrong_scope_state(row, "last_landed_attested is a stage gate — it has no release meaning"));
            }
        }
        return out;
    }

    std::expected<std::vector<GoalGateState>, Error> compute_stage_gates(Database& db, std::string_view stage_id)
    {
        auto members = stage_members(db, stage_id);
        if (!members)
        {
            return std::unexpected(members.error());
        }
        return compute_stage_gates(db, stage_id, *members);
    }

    std::expected<std::vector<GoalGateState>, Error> compute_stage_gates(
        Database& db, std::string_view stage_id, const WorkScopeMembers& members)
    {
        auto goal_id = stage_goal_id(db, stage_id);
        if (!goal_id)
        {
            return std::unexpected(goal_id.error());
        }
        auto rows = list_goal_gates(db, *goal_id, stage_id);
        if (!rows)
        {
            return std::unexpected(rows.error());
        }
        std::vector<GoalGateState> out;
        for (const auto& row : *rows)
        {
            if (row.kind == "manual")
            {
                out.push_back(manual_state(row));
            }
            else if (row.kind == "members_done")
            {
                out.push_back(members_state(row, members));
            }
            else if (row.kind == "questions_closed")
            {
                auto state = questions_state(db, row, members);
                if (!state)
                {
                    return std::unexpected(state.error());
                }
                out.push_back(std::move(*state));
            }
            else if (row.kind == "last_landed_attested")
            {
                auto state = last_landed_state(db, row, stage_id);
                if (!state)
                {
                    return std::unexpected(state.error());
                }
                out.push_back(std::move(*state));
            }
            else
            {
                out.push_back(wrong_scope_state(row, row.kind + " is a release gate — it has no stage meaning"));
            }
        }
        return out;
    }
} // namespace kaarne::Storage
