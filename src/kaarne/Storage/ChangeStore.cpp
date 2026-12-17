// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Storage/ChangeStore.hpp"

#include "kaarne/Storage/GateAttestationStore.hpp"
#include "kaarne/Storage/Statement.hpp"

#include <algorithm>
#include <cctype>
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

        [[nodiscard]] std::string lower(std::string_view value)
        {
            std::string out(value);
            std::transform(out.begin(), out.end(), out.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            return out;
        }

        // `c.` prefixed so the goal/stage joins below can share it.
        constexpr std::string_view kSelect =
            "SELECT c.change_id, COALESCE(c.task_id, ''), c.session_id, c.repo_id, COALESCE(c.branch, ''), COALESCE(c.base_sha, ''), "
            "c.head_sha, COALESCE(c.attestation_id, ''), COALESCE(c.merged_tip, ''), c.status, c.created_at, COALESCE(c.landed_at, ''), "
            "COALESCE(c.flow_step, ''), COALESCE(c.flow_step_at, ''), COALESCE(c.flow_exception, ''), COALESCE(c.flow_ok_sent_sha, '') "
            "FROM change c ";
        constexpr std::string_view kNewestFirst = " ORDER BY c.created_at DESC, c.{SEQ} DESC";

        // Goal resolution (ChangeStore.hpp): the task's own override first,
        // the plan's default only while the task resolves to the plan's goal.
        constexpr std::string_view kTaskPlanJoin = "JOIN task t ON t.task_id = c.task_id LEFT JOIN plan p ON p.plan_id = t.plan_id ";
        constexpr std::string_view kResolvedGoal = "COALESCE(t.goal_id, p.goal_id)";
        constexpr std::string_view kResolvedStage =
            "COALESCE(t.stage_id, CASE WHEN t.goal_id IS NULL OR t.goal_id = p.goal_id THEN p.stage_id END)";

        [[nodiscard]] std::expected<std::vector<ChangeRow>, Error> collect(Statement& stmt)
        {
            std::vector<ChangeRow> out;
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
                ChangeRow change{
                    .change_id = stmt.column_text(0),
                    .task_id = stmt.column_text(1),
                    .session_id = stmt.column_text(2),
                    .repo_id = std::nullopt,
                    .branch = stmt.column_text(4),
                    .base_sha = stmt.column_text(5),
                    .head_sha = stmt.column_text(6),
                    .attestation_id = stmt.column_text(7),
                    .merged_tip = stmt.column_text(8),
                    .status = stmt.column_text(9),
                    .created_at = stmt.column_text(10),
                    .landed_at = stmt.column_text(11),
                    .flow_step = stmt.column_text(12),
                    .flow_step_at = stmt.column_text(13),
                    .flow_exception = stmt.column_text(14),
                    .flow_ok_sent_sha = stmt.column_text(15),
                };
                if (!stmt.column_is_null(3))
                {
                    change.repo_id = stmt.column_int64(3);
                }
                out.push_back(std::move(change));
            }
            return out;
        }

        [[nodiscard]] std::expected<std::vector<ChangeRow>, Error> query(Database& db, const std::string& sql, std::string_view id)
        {
            auto stmt = Statement::create(db, sql);
            if (!stmt)
            {
                return std::unexpected(stmt.error());
            }
            if (auto r = stmt->bind(1, id); !r)
            {
                return std::unexpected(r.error());
            }
            return collect(*stmt);
        }

        [[nodiscard]] std::expected<std::optional<std::string>, Error> find_change_id(
            Database& db, std::string_view head_sha, std::string_view session_id)
        {
            auto stmt = Statement::create(db, "SELECT change_id FROM change WHERE head_sha = ? AND session_id = ?");
            if (!stmt)
            {
                return std::unexpected(stmt.error());
            }
            const std::string head = lower(head_sha);
            if (auto r = bind_values(*stmt, {std::string_view(head), session_id}); !r)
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
                return std::optional<std::string>{};
            }
            return std::optional<std::string>{stmt->column_text(0)};
        }
    } // namespace

    std::expected<std::string, Error> upsert_gated_change(Database& db, const ChangeGatedDraft& draft)
    {
        if (draft.session_id.empty())
        {
            return std::unexpected(Error{.code = 0, .message = "change: a gated change needs the session it came through"});
        }
        if (!is_full_commit_sha(draft.head_sha))
        {
            return std::unexpected(Error{.code = 0, .message = "change: head_sha must be a full 40-hex commit — got '" + draft.head_sha + "'"});
        }
        if (!draft.base_sha.empty() && !is_full_commit_sha(draft.base_sha))
        {
            return std::unexpected(Error{.code = 0, .message = "change: base_sha must be a full 40-hex commit — got '" + draft.base_sha + "'"});
        }
        const std::string head = lower(draft.head_sha);
        const std::string base = lower(draft.base_sha);
        // Idempotent on (head_sha, session_id): non-empty incoming fields win,
        // an empty one keeps what is stored; status is never written here, so
        // a landed row stays landed.
        auto upsert = Statement::create(
            db,
            "INSERT INTO change (task_id, session_id, repo_id, branch, base_sha, head_sha, attestation_id, status) "
            "VALUES (?, ?, ?, ?, ?, ?, ?, 'gated') "
            "ON CONFLICT(head_sha, session_id) DO UPDATE SET "
            "task_id = COALESCE(excluded.task_id, change.task_id), repo_id = COALESCE(excluded.repo_id, change.repo_id), "
            "branch = COALESCE(excluded.branch, change.branch), base_sha = COALESCE(excluded.base_sha, change.base_sha), "
            "attestation_id = COALESCE(excluded.attestation_id, change.attestation_id)");
        if (!upsert)
        {
            return std::unexpected(upsert.error());
        }
        Bindable repo = std::monostate{};
        if (draft.repo_id)
        {
            repo = *draft.repo_id;
        }
        if (auto r = bind_values(
                *upsert, {text_or_null(draft.task_id), std::string_view(draft.session_id), repo, text_or_null(draft.branch),
                          text_or_null(base), std::string_view(head), text_or_null(draft.attestation_id)});
            !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = upsert->step(); !r)
        {
            return std::unexpected(r.error());
        }
        auto id = find_change_id(db, head, draft.session_id);
        if (!id)
        {
            return std::unexpected(id.error());
        }
        if (!*id)
        {
            return std::unexpected(Error{.code = 0, .message = "change: upsert left no row for (head_sha, session_id)"});
        }
        return **id;
    }

    std::expected<std::optional<std::string>, Error> mark_change_landed(
        Database& db, std::string_view head_sha, std::string_view session_id, std::string_view merged_tip)
    {
        if (!is_full_commit_sha(merged_tip))
        {
            return std::unexpected(Error{.code = 0, .message = "change: merged_tip must be a full 40-hex commit — got '" + std::string(merged_tip) + "'"});
        }
        auto id = find_change_id(db, head_sha, session_id);
        if (!id || !*id)
        {
            return id;
        }
        const std::string tip = lower(merged_tip);
        auto update = Statement::create(
            db,
            "UPDATE change SET status = 'landed', merged_tip = ?, landed_at = {NOW_ISO} "
            "WHERE change_id = ? AND status = 'gated'");
        if (!update)
        {
            return std::unexpected(update.error());
        }
        if (auto r = bind_values(*update, {std::string_view(tip), std::string_view(**id)}); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = update->step(); !r)
        {
            return std::unexpected(r.error());
        }
        return id;
    }

    std::expected<std::optional<ChangeRow>, Error> get_change(Database& db, std::string_view change_id)
    {
        auto rows = query(db, std::string(kSelect) + "WHERE c.change_id = ?", change_id);
        if (!rows)
        {
            return std::unexpected(rows.error());
        }
        if (rows->empty())
        {
            return std::optional<ChangeRow>{};
        }
        return std::optional<ChangeRow>{std::move(rows->front())};
    }

    bool is_change_flow_step(std::string_view step)
    {
        return std::find(kChangeFlowSteps.begin(), kChangeFlowSteps.end(), step) != kChangeFlowSteps.end();
    }

    std::expected<bool, Error> set_change_flow_state(Database& db, std::string_view change_id, const ChangeFlowUpdate& update)
    {
        if (update.step && !update.step->empty() && !is_change_flow_step(*update.step))
        {
            return std::unexpected(Error{.code = 0, .message = "change: unknown flow step '" + *update.step + "'"});
        }
        if (update.ok_sent_sha && !update.ok_sent_sha->empty() && !is_full_commit_sha(*update.ok_sent_sha))
        {
            return std::unexpected(
                Error{.code = 0, .message = "change: flow_ok_sent_sha must be a full 40-hex commit — got '" + *update.ok_sent_sha + "'"});
        }
        auto current = get_change(db, change_id);
        if (!current)
        {
            return std::unexpected(current.error());
        }
        if (!current->has_value())
        {
            return false;
        }
        const ChangeRow& row = **current;
        const std::string step = update.step.value_or(row.flow_step);
        const std::string exception = update.exception.value_or(row.flow_exception);
        const std::string ok_sent = update.ok_sent_sha ? lower(*update.ok_sent_sha) : row.flow_ok_sent_sha;
        const bool step_moved = update.step.has_value() && *update.step != row.flow_step;
        const bool explicit_at = step_moved && !update.step_at.empty();
        // flow_step_at is kept unless the step moved; then the caller's clock or now.
        std::string sql = "UPDATE change SET flow_step = ?, flow_exception = ?, flow_ok_sent_sha = ?";
        if (step_moved)
        {
            sql += explicit_at ? ", flow_step_at = ?" : ", flow_step_at = {NOW_ISO}";
        }
        sql += " WHERE change_id = ?";
        auto stmt = Statement::create(db, sql);
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        const auto bound = explicit_at
            ? bind_values(*stmt, {text_or_null(step), text_or_null(exception), text_or_null(ok_sent), std::string_view(update.step_at), change_id})
            : bind_values(*stmt, {text_or_null(step), text_or_null(exception), text_or_null(ok_sent), change_id});
        if (!bound)
        {
            return std::unexpected(bound.error());
        }
        if (auto r = stmt->step(); !r)
        {
            return std::unexpected(r.error());
        }
        return true;
    }

    std::expected<std::vector<ChangeRow>, Error> list_flow_candidate_changes(Database& db, std::int64_t limit)
    {
        auto stmt = Statement::create(
            db, std::string(kSelect) + "WHERE c.task_id IS NOT NULL AND (c.flow_step IS NULL OR c.flow_step <> 'landed')" +
                    std::string(kNewestFirst) + " LIMIT ?");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = stmt->bind(1, limit); !r)
        {
            return std::unexpected(r.error());
        }
        return collect(*stmt);
    }

    std::expected<std::vector<ChangeRow>, Error> list_changes_by_task(Database& db, std::string_view task_id)
    {
        return query(db, std::string(kSelect) + "WHERE c.task_id = ?" + std::string(kNewestFirst), task_id);
    }

    std::expected<std::vector<ChangeRow>, Error> list_changes_by_goal(Database& db, std::string_view goal_id)
    {
        return query(
            db, std::string(kSelect) + std::string(kTaskPlanJoin) + "WHERE " + std::string(kResolvedGoal) + " = ?" + std::string(kNewestFirst),
            goal_id);
    }

    std::expected<std::vector<ChangeRow>, Error> list_changes_by_stage(Database& db, std::string_view stage_id)
    {
        return query(
            db, std::string(kSelect) + std::string(kTaskPlanJoin) + "WHERE " + std::string(kResolvedStage) + " = ?" + std::string(kNewestFirst),
            stage_id);
    }

    std::expected<ChangeCounts, Error> count_changes_by_goal(Database& db, std::string_view goal_id)
    {
        auto stmt = Statement::create(
            db,
            "SELECT COALESCE(SUM(CASE WHEN c.status = 'gated' THEN 1 ELSE 0 END), 0), "
            "COALESCE(SUM(CASE WHEN c.status = 'landed' THEN 1 ELSE 0 END), 0) FROM change c " + std::string(kTaskPlanJoin) +
                "WHERE " + std::string(kResolvedGoal) + " = ?");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = stmt->bind(1, goal_id); !r)
        {
            return std::unexpected(r.error());
        }
        auto row = stmt->step();
        if (!row)
        {
            return std::unexpected(row.error());
        }
        return ChangeCounts{.gated = stmt->column_int64(0), .landed = stmt->column_int64(1)};
    }

    // ---- The two joined change reads ----
    //
    // Moved unchanged from Mcp/Tools/ToolsWork.cpp (read_changes, the agent
    // shape) and Mcp/ApiRoutes.cpp (read_api_changes, the browser shape):
    // each keeps its own resolution constants, WHERE builder, joins, COUNT
    // and SELECT text. Only the JSON shaping stayed with the callers.
    namespace
    {
        constexpr std::string_view kChangeResolvedGoal = "COALESCE(t.goal_id, p.goal_id)";
        constexpr std::string_view kChangeResolvedStage =
            "COALESCE(t.stage_id, CASE WHEN t.goal_id IS NULL OR t.goal_id = p.goal_id THEN p.stage_id END)";

        [[nodiscard]] std::string change_where(const ChangeReadFilter& filter, std::vector<std::string>& binds)
        {
            std::string where = " WHERE 1 = 1";
            if (!filter.change_id.empty())
            {
                where += " AND c.change_id = ?";
                binds.push_back(filter.change_id);
            }
            if (!filter.goal_id.empty())
            {
                where += " AND " + std::string(kChangeResolvedGoal) + " = ?";
                binds.push_back(filter.goal_id);
            }
            if (!filter.stage_id.empty())
            {
                where += " AND " + std::string(kChangeResolvedStage) + " = ?";
                binds.push_back(filter.stage_id);
            }
            if (!filter.plan_id.empty())
            {
                where += " AND t.plan_id = ?";
                binds.push_back(filter.plan_id);
            }
            if (!filter.status.empty())
            {
                where += " AND c.status = ?";
                binds.push_back(filter.status);
            }
            if (filter.workspace_id)
            {
                // A change with no task is placed by its repo's workspace.
                const std::string ws = std::to_string(*filter.workspace_id);
                where += " AND (t.workspace_id = " + ws +
                    " OR (c.task_id IS NULL AND c.repo_id IN (SELECT repo_id FROM repo WHERE workspace_id = " + ws + ")))";
            }
            return where;
        }

        constexpr std::string_view kApiChangeResolvedGoal = "COALESCE(t.goal_id, p.goal_id)";
        constexpr std::string_view kApiChangeResolvedStage =
            "COALESCE(t.stage_id, CASE WHEN t.goal_id IS NULL OR t.goal_id = p.goal_id THEN p.stage_id END)";
        [[nodiscard]] std::string api_change_joins()
        {
            return std::string(" FROM change c LEFT JOIN task t ON t.task_id = c.task_id LEFT JOIN plan p ON p.plan_id = t.plan_id ") +
                "LEFT JOIN repo rp ON rp.repo_id = c.repo_id LEFT JOIN goal g ON g.goal_id = " + std::string(kApiChangeResolvedGoal) +
                " LEFT JOIN goal_stage s ON s.stage_id = " + std::string(kApiChangeResolvedStage) +
                " LEFT JOIN gate_attestation ga ON ga.attestation_id = c.attestation_id";
        }

        [[nodiscard]] std::string api_change_where(const ChangeReadFilter& filter, std::vector<std::string>& binds)
        {
            std::string where = " WHERE 1 = 1";
            const auto add = [&](const std::string& clause, const std::string& value) {
                where += " AND " + clause + " = ?";
                binds.push_back(value);
            };
            if (!filter.change_id.empty())
            {
                add("c.change_id", filter.change_id);
            }
            if (!filter.goal_id.empty())
            {
                add(std::string(kApiChangeResolvedGoal), filter.goal_id);
            }
            if (!filter.stage_id.empty())
            {
                add(std::string(kApiChangeResolvedStage), filter.stage_id);
            }
            if (!filter.plan_id.empty())
            {
                add("t.plan_id", filter.plan_id);
            }
            if (!filter.status.empty())
            {
                add("c.status", filter.status);
            }
            if (filter.workspace_id)
            {
                // A change with no task is placed by its repo's workspace.
                const std::string ws = std::to_string(*filter.workspace_id);
                where += " AND COALESCE(t.workspace_id, rp.workspace_id) = " + ws;
            }
            return where;
        }
    } // namespace

    std::expected<std::vector<ChangeReadRow>, Error> read_tool_change_rows(
        Database& db, const ChangeReadFilter& filter, std::int64_t limit, std::int64_t offset, std::int64_t* total)
    {
        const std::string joins = std::string(" FROM change c LEFT JOIN task t ON t.task_id = c.task_id LEFT JOIN plan p ON p.plan_id = t.plan_id ") +
            "LEFT JOIN goal g ON g.goal_id = " + std::string(kChangeResolvedGoal) +
            " LEFT JOIN goal_stage s ON s.stage_id = " + std::string(kChangeResolvedStage) +
            " LEFT JOIN gate_attestation ga ON ga.attestation_id = c.attestation_id";
        std::vector<std::string> binds;
        const std::string where = change_where(filter, binds);
        if (total != nullptr)
        {
            auto count = Storage::Statement::create(db, "SELECT COUNT(*)" + joins + where);
            if (!count)
            {
                return std::unexpected(count.error());
            }
            for (std::size_t i = 0; i < binds.size(); ++i)
            {
                if (auto r = count->bind(static_cast<int>(i + 1), binds[i]); !r)
                {
                    return std::unexpected(r.error());
                }
            }
            auto row = count->step();
            if (!row)
            {
                return std::unexpected(row.error());
            }
            *total = *row ? count->column_int64(0) : 0;
        }
        auto stmt = Storage::Statement::create(
            db,
            "SELECT c.change_id, COALESCE(c.task_id, ''), c.session_id, COALESCE(c.branch, ''), COALESCE(c.base_sha, ''), c.head_sha, "
            "COALESCE(c.attestation_id, ''), COALESCE(c.merged_tip, ''), c.status, c.created_at, COALESCE(c.landed_at, ''), "
            "COALESCE(t.title, ''), COALESCE(t.plan_id, ''), COALESCE(p.title, ''), "
            "COALESCE(" + std::string(kChangeResolvedGoal) + ", ''), COALESCE(g.title, ''), "
            "COALESCE(" + std::string(kChangeResolvedStage) + ", ''), COALESCE(s.title, ''), "
            "COALESCE(ga.scope, ''), COALESCE(ga.cases_total, -1), COALESCE(ga.created_at, ''), COALESCE(ga.build_job_id, '')" +
                joins + where + " ORDER BY c.created_at DESC, c.{SEQ} DESC LIMIT ? OFFSET ?");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        int index = 1;
        for (const auto& value : binds)
        {
            if (auto r = stmt->bind(index++, value); !r)
            {
                return std::unexpected(r.error());
            }
        }
        if (auto r = stmt->bind(index++, limit); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = stmt->bind(index, offset); !r)
        {
            return std::unexpected(r.error());
        }
        std::vector<ChangeReadRow> out;
        while (true)
        {
            auto row = stmt->step();
            if (!row)
            {
                return std::unexpected(row.error());
            }
            if (!*row)
            {
                break;
            }
            ChangeReadRow change;
            change.change_id = stmt->column_text(0);
            change.task_id = stmt->column_text(1);
            change.session_id = stmt->column_text(2);
            change.branch = stmt->column_text(3);
            change.base_sha = stmt->column_text(4);
            change.head_sha = stmt->column_text(5);
            change.attestation_id = stmt->column_text(6);
            change.merged_tip = stmt->column_text(7);
            change.status = stmt->column_text(8);
            change.created_at = stmt->column_text(9);
            change.landed_at = stmt->column_text(10);
            change.task_title = stmt->column_text(11);
            change.plan_id = stmt->column_text(12);
            change.plan_title = stmt->column_text(13);
            change.goal_id = stmt->column_text(14);
            change.goal_title = stmt->column_text(15);
            change.stage_id = stmt->column_text(16);
            change.stage_title = stmt->column_text(17);
            change.attestation_scope = stmt->column_text(18);
            change.attestation_cases_total = stmt->column_int64(19);
            change.attestation_created_at = stmt->column_text(20);
            change.build_job_id = stmt->column_text(21);
            out.push_back(std::move(change));
        }
        return out;
    }

    std::expected<std::vector<ChangeReadRow>, Error> read_api_change_rows(
        Database& db, const ChangeReadFilter& filter, std::int64_t limit, std::int64_t offset, std::int64_t* total)
    {
        const std::string joins = api_change_joins();
        std::vector<std::string> binds;
        const std::string where = api_change_where(filter, binds);
        if (total != nullptr)
        {
            auto count = Storage::Statement::create(db, "SELECT COUNT(*)" + joins + where);
            if (!count)
            {
                return std::unexpected(count.error());
            }
            for (std::size_t i = 0; i < binds.size(); ++i)
            {
                if (auto bound = count->bind(static_cast<int>(i + 1), binds[i]); !bound)
                {
                    return std::unexpected(bound.error());
                }
            }
            auto row = count->step();
            if (!row)
            {
                return std::unexpected(row.error());
            }
            *total = *row ? count->column_int64(0) : 0;
        }
        auto stmt = Storage::Statement::create(
            db,
            "SELECT c.change_id, COALESCE(c.task_id, ''), c.session_id, COALESCE(c.branch, ''), COALESCE(c.base_sha, ''), c.head_sha, "
            "COALESCE(c.attestation_id, ''), COALESCE(c.merged_tip, ''), c.status, c.created_at, COALESCE(c.landed_at, ''), "
            "COALESCE(t.title, ''), COALESCE(t.plan_id, ''), COALESCE(p.title, ''), "
            "COALESCE(" + std::string(kApiChangeResolvedGoal) + ", ''), COALESCE(g.title, ''), COALESCE(g.tag, ''), "
            "COALESCE(" + std::string(kApiChangeResolvedStage) + ", ''), COALESCE(s.title, ''), "
            "COALESCE(ga.scope, ''), COALESCE(ga.cases_total, -1), COALESCE(ga.created_at, ''), COALESCE(ga.build_job_id, ''), "
            "COALESCE(t.workspace_id, rp.workspace_id, 0)" + joins + where + " ORDER BY c.created_at DESC, c.{SEQ} DESC LIMIT ? OFFSET ?");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        int index = 1;
        for (const auto& value : binds)
        {
            if (auto bound = stmt->bind(index++, value); !bound)
            {
                return std::unexpected(bound.error());
            }
        }
        if (auto bound = stmt->bind(index++, limit); !bound)
        {
            return std::unexpected(bound.error());
        }
        if (auto bound = stmt->bind(index, offset); !bound)
        {
            return std::unexpected(bound.error());
        }
        std::vector<ChangeReadRow> out;
        while (true)
        {
            auto row = stmt->step();
            if (!row)
            {
                return std::unexpected(row.error());
            }
            if (!*row)
            {
                break;
            }
            ChangeReadRow change;
            change.change_id = stmt->column_text(0);
            change.task_id = stmt->column_text(1);
            change.session_id = stmt->column_text(2);
            change.branch = stmt->column_text(3);
            change.base_sha = stmt->column_text(4);
            change.head_sha = stmt->column_text(5);
            change.attestation_id = stmt->column_text(6);
            change.merged_tip = stmt->column_text(7);
            change.status = stmt->column_text(8);
            change.created_at = stmt->column_text(9);
            change.landed_at = stmt->column_text(10);
            change.task_title = stmt->column_text(11);
            change.plan_id = stmt->column_text(12);
            change.plan_title = stmt->column_text(13);
            change.goal_id = stmt->column_text(14);
            change.goal_title = stmt->column_text(15);
            change.goal_tag = stmt->column_text(16);
            change.stage_id = stmt->column_text(17);
            change.stage_title = stmt->column_text(18);
            change.attestation_scope = stmt->column_text(19);
            change.attestation_cases_total = stmt->column_int64(20);
            change.attestation_created_at = stmt->column_text(21);
            change.build_job_id = stmt->column_text(22);
            change.workspace_id = stmt->column_int64(23);
            out.push_back(std::move(change));
        }
        return out;
    }

    bool change_joins_attestation(Database& db, std::string_view task_id, std::string_view attestation_id, std::string_view session_id)
    {
        bool verified = false;
        auto joined = Statement::create(db, "SELECT 1 FROM change WHERE task_id = ? AND attestation_id = ? AND session_id = ? LIMIT 1");
        if (joined && joined->bind(1, task_id) && joined->bind(2, attestation_id) && joined->bind(3, session_id))
        {
            auto joined_row = joined->step();
            verified = joined_row && *joined_row;
        }
        return verified;
    }
} // namespace kaarne::Storage
