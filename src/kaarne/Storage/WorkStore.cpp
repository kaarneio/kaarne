// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Storage/WorkStore.hpp"

#include "kaarne/Storage/OrgChartStore.hpp"
#include "kaarne/Storage/RenamePath.hpp" // symbol_id_predecessors
#include "kaarne/Storage/SearchIndex.hpp"
#include "kaarne/Storage/Statement.hpp"

#include <algorithm>
#include <cctype>
#include <string>
#include <tuple>
#include <unordered_map>
#include <unordered_set>

namespace kaarne::Storage
{
    namespace
    {
        // Same shape as MemoryStore's generate_memory_id and for the same
        // reason: work items are user-authored, not content-addressed, so
        // SQLite's own randomblob is the id source rather than a UUID
        // library.
        [[nodiscard]] std::expected<std::string, Error> generate_work_id(Database& db)
        {
            auto stmt = Statement::create(db, "SELECT {NEWID()}");
            if (!stmt)
            {
                return std::unexpected(stmt.error());
            }
            auto row = stmt->step();
            if (!row)
            {
                return std::unexpected(row.error());
            }
            return stmt->column_text(0);
        }

        [[nodiscard]] std::expected<void, Error> bind_text_or_null(Statement& stmt, int index, std::string_view value)
        {
            if (value.empty())
            {
                return stmt.bind_null(index);
            }
            return stmt.bind(index, value);
        }

        [[nodiscard]] std::expected<void, Error> bind_int_or_null(Statement& stmt, int index, const std::optional<std::int64_t>& value)
        {
            if (!value)
            {
                return stmt.bind_null(index);
            }
            return stmt.bind(index, *value);
        }

        [[nodiscard]] std::expected<bool, Error> row_exists(Database& db, const char* sql, std::string_view id)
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
            auto row = stmt->step();
            if (!row)
            {
                return std::unexpected(row.error());
            }
            return *row;
        }

        [[nodiscard]] std::expected<void, Error> validate_priority(int priority)
        {
            if (priority < 0 || priority > 3)
            {
                return std::unexpected(Error{
                    .code = 0,
                    .message = "priority must be 0 (low), 1 (normal), 2 (high), or 3 (critical) — got " + std::to_string(priority)});
            }
            return {};
        }

        // The schema's FK only proves `stage_id` names a REAL
        // stage; it can't cross-reference goal_stage.goal_id against a
        // sibling plan/task row's own resolved goal_id (SQLite table CHECK
        // constraints can't join). This is that missing half, shared by
        // every write path that accepts a stage_id (insert_task,
        // create_plan, update_task, update_plan): `resolved_goal_id`
        // empty means the plan/task has no goal to validate against at
        // all (a stage always belongs to exactly one goal), which is
        // refused just as firmly as a mismatched one.
        [[nodiscard]] std::expected<void, Error> validate_stage_in_goal(
            Database& db, std::string_view stage_id, std::string_view resolved_goal_id)
        {
            if (resolved_goal_id.empty())
            {
                return std::unexpected(Error{
                    .code = 0,
                    .message = "stage_id: a stage belongs to a goal — this plan/task has no resolvable goal to validate it "
                               "against (set `goal` first, directly or via its plan)"});
            }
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
                return std::unexpected(Error{.code = 0, .message = "stage_id: no stage with id `" + std::string(stage_id) + "`"});
            }
            if (stmt->column_text(0) != resolved_goal_id)
            {
                return std::unexpected(Error{
                    .code = 0,
                    .message = "stage_id: stage `" + std::string(stage_id) +
                        "` belongs to a different goal — a plan/task can only use a stage within its own goal"});
            }
            return {};
        }

        // insert_task/update_task's own lookup: a plan's goal_id, empty
        // string for "no such plan" or "plan has none" alike (callers
        // here always already know the plan exists by the time they ask).
        [[nodiscard]] std::expected<std::string, Error> plan_goal_id(Database& db, std::string_view plan_id)
        {
            auto stmt = Statement::create(db, "SELECT COALESCE(goal_id, '') FROM plan WHERE plan_id = ?");
            if (!stmt)
            {
                return std::unexpected(stmt.error());
            }
            if (auto r = stmt->bind(1, plan_id); !r)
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
                return std::string{};
            }
            return stmt->column_text(0);
        }

        // waits_on: one SQL expression, shared by both link readers, that
        // yields 1/0 for a waits_on row and NULL for any other relation.
        // task: done|cancelled; question: answered|withdrawn; change:
        // landed; memory (a ruling): never resolved while the link stands.
        constexpr std::string_view kWaitsOnResolvedSql =
            "CASE WHEN work_link.relation = 'waits_on' THEN CASE work_link.target_kind "
            "WHEN 'task' THEN CASE WHEN EXISTS(SELECT 1 FROM task wt WHERE wt.task_id = work_link.target_id "
            "AND wt.status IN ('done', 'cancelled')) THEN 1 ELSE 0 END "
            "WHEN 'question' THEN CASE WHEN EXISTS(SELECT 1 FROM question wq WHERE wq.question_id = work_link.target_id "
            "AND wq.status IN ('answered', 'withdrawn')) THEN 1 ELSE 0 END "
            "WHEN 'change' THEN CASE WHEN EXISTS(SELECT 1 FROM change wc WHERE wc.change_id = work_link.target_id "
            "AND wc.status = 'landed') THEN 1 ELSE 0 END "
            "ELSE 0 END ELSE NULL END";

        // A waits_on link on a TASK must name an existing, visible
        // task | question | memory | change. `viewer` is the writing
        // principal (nullopt = the operator, who sees everything); a
        // private memory is visible only to its author, a task/question
        // only inside the owner task's workspace, a change only when it is
        // placed there or nowhere. Reasons are written for the
        // agent that gets the refusal. This is the ONE place a waits_on
        // target is judged: insert_work_links calls it for every task owner.
        [[nodiscard]] std::expected<void, Error> check_waits_on_links(
            Database& db, std::string_view owner_id, const std::vector<WorkLink>& links, std::optional<std::int64_t> viewer)
        {
            for (const auto& link : links)
            {
                if (link.relation != "waits_on")
                {
                    continue;
                }
                const auto refuse = [&](const std::string& why) {
                    return std::unexpected(Error{
                        .code = 0,
                        .message = "waits_on " + link.target_kind + " `" + link.target_id + "` refused: " + why +
                                   " (a task can wait on a task, question, memory or change)"});
                };
                if (link.target_kind != "task" && link.target_kind != "question" && link.target_kind != "memory" &&
                    link.target_kind != "change")
                {
                    return refuse("targetKind must be task, question, memory or change");
                }
                if (link.target_kind == "task" && link.target_id == owner_id)
                {
                    return refuse("a task cannot wait on itself");
                }
                std::string sql;
                if (link.target_kind == "task")
                {
                    sql = "SELECT 1 FROM task t JOIN task o ON o.task_id = ?2 WHERE t.task_id = ?1 AND t.workspace_id = o.workspace_id";
                }
                else if (link.target_kind == "question")
                {
                    sql = "SELECT 1 FROM question q JOIN task o ON o.task_id = ?2 WHERE q.question_id = ?1 AND q.workspace_id = o.workspace_id";
                }
                else if (link.target_kind == "memory")
                {
                    sql = "SELECT 1 FROM memory m JOIN task o ON o.task_id = ?2 WHERE m.memory_id = ?1 "
                          "AND (m.workspace_id IS NULL OR m.workspace_id = o.workspace_id)";
                    if (viewer)
                    {
                        sql += " AND (m.visibility = 'workspace' OR m.author_id = ?3)";
                    }
                }
                else
                {
                    // `change` has no workspace column. A change is
                    // placed by its task's workspace, else (no task row) by
                    // its repo's -- the placement GET /api/changes filters
                    // by (ChangeStore's api_change_where). One placed in
                    // another workspace is refused like a foreign task; one
                    // placed nowhere (no task row, no repo workspace) is
                    // visible to every task, as a NULL-workspace memory is.
                    sql = "SELECT 1 FROM change c JOIN task o ON o.task_id = ?2 "
                          "LEFT JOIN task ct ON ct.task_id = c.task_id LEFT JOIN repo cr ON cr.repo_id = c.repo_id "
                          "WHERE c.change_id = ?1 AND (COALESCE(ct.workspace_id, cr.workspace_id) IS NULL "
                          "OR COALESCE(ct.workspace_id, cr.workspace_id) = o.workspace_id)";
                }
                auto stmt = Statement::create(db, sql);
                if (!stmt)
                {
                    return std::unexpected(stmt.error());
                }
                if (auto r = stmt->bind(1, link.target_id); !r)
                {
                    return std::unexpected(r.error());
                }
                if (auto r = stmt->bind(2, owner_id); !r)
                {
                    return std::unexpected(r.error());
                }
                if (link.target_kind == "memory" && viewer)
                {
                    if (auto r = stmt->bind(3, *viewer); !r)
                    {
                        return std::unexpected(r.error());
                    }
                }
                auto row = stmt->step();
                if (!row)
                {
                    return std::unexpected(row.error());
                }
                if (!*row)
                {
                    return refuse("no such " + link.target_kind + " is visible to this task");
                }
            }
            return {};
        }

        [[nodiscard]] std::expected<void, Error> insert_work_links(
            Database& db, std::string_view owner_kind, std::string_view owner_id, const std::vector<WorkLink>& links,
            std::optional<std::int64_t> viewer = std::nullopt)
        {
            if (owner_kind == "task")
            {
                if (auto r = check_waits_on_links(db, owner_id, links, viewer); !r)
                {
                    return r;
                }
            }
            for (const auto& link : links)
            {
                auto stmt = Statement::create(
                    db,
                    "INSERT INTO work_link (owner_kind, owner_id, target_kind, target_id, relation) VALUES (?, ?, ?, ?, ?) "
                    "ON CONFLICT(owner_kind, owner_id, target_kind, target_id, relation) DO NOTHING");
                if (!stmt)
                {
                    return std::unexpected(stmt.error());
                }
                if (auto r = stmt->bind(1, owner_kind); !r)
                {
                    return std::unexpected(r.error());
                }
                if (auto r = stmt->bind(2, owner_id); !r)
                {
                    return std::unexpected(r.error());
                }
                if (auto r = stmt->bind(3, link.target_kind); !r)
                {
                    return std::unexpected(r.error());
                }
                if (auto r = stmt->bind(4, link.target_id); !r)
                {
                    return std::unexpected(r.error());
                }
                if (auto r = stmt->bind(5, link.relation); !r)
                {
                    return std::unexpected(r.error());
                }
                if (auto r = stmt->step(); !r)
                {
                    return std::unexpected(r.error());
                }
            }
            return {};
        }

        [[nodiscard]] std::expected<std::vector<WorkLink>, Error> fetch_links(
            Database& db, std::string_view owner_kind, std::string_view owner_id)
        {
            auto stmt = Statement::create(
                db,
                "SELECT target_kind, target_id, relation, " + std::string(kWaitsOnResolvedSql) + " FROM work_link "
                "WHERE owner_kind = ? AND owner_id = ? ORDER BY target_kind, target_id, relation");
            if (!stmt)
            {
                return std::unexpected(stmt.error());
            }
            if (auto r = stmt->bind(1, owner_kind); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = stmt->bind(2, owner_id); !r)
            {
                return std::unexpected(r.error());
            }
            std::vector<WorkLink> out;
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
                out.push_back(WorkLink{
                    .target_kind = stmt->column_text(0),
                    .target_id = stmt->column_text(1),
                    .relation = stmt->column_text(2),
                    .target_resolved = stmt->column_is_null(3) ? std::nullopt : std::optional<bool>(stmt->column_int64(3) != 0),
                });
            }
            return out;
        }

        // The work corpus's search entry for one owner (SearchIndex --
        // work_fts today).
        [[nodiscard]] std::expected<void, Error> insert_work_fts(
            Database& db, std::string_view owner_kind, std::string_view owner_id, std::string_view title, std::string_view body)
        {
            return search_index(db).index_work(db, owner_kind, owner_id, title, body);
        }

        // The work corpus's entry IS mutable now (the whole reason
        // the write-once rule existed — "work_fts stays write-once per
        // row" — no longer holds); SearchIndex::update_work rewrites the
        // owner's title/body in place.
        [[nodiscard]] std::expected<void, Error> update_work_fts(
            Database& db, std::string_view owner_kind, std::string_view owner_id, std::string_view title, std::string_view body)
        {
            return search_index(db).update_work(db, owner_kind, owner_id, title, body);
        }

        // The edit-history trail's one write path, shared by
        // every editable field on every entity kind. Called with the
        // field's CURRENT value (read by the caller just before this)
        // ahead of the UPDATE that changes it — old_value empty stores as
        // NULL ("was empty/unset"), the standing bind_text_or_null
        // convention. `reason` is
        // the SAME general column for every field this function serves,
        // not a goal_id-only special case — nullopt for every existing
        // caller today (none of title/summary/doc_path's own update paths
        // collect one yet); the first real value comes from PlanUpdate's
        // own goal_reason once the dashboard modal exists.
        [[nodiscard]] std::expected<void, Error> record_edit_history(
            Database& db, std::string_view entity_kind, std::string_view entity_id, std::string_view field_name,
            std::string_view old_value, std::optional<std::int64_t> edited_by,
            std::optional<std::string_view> reason = std::nullopt, const std::optional<std::string>& note_kind = std::nullopt,
            const std::optional<std::string>& note_title = std::nullopt)
        {
            auto history_id = generate_work_id(db);
            if (!history_id)
            {
                return std::unexpected(history_id.error());
            }
            // v135: note_kind / note_title bind NULL when absent,
            // so an untyped row is exactly the row it was before.
            auto stmt = Statement::create(
                db,
                "INSERT INTO work_edit_history (history_id, entity_kind, entity_id, field_name, old_value, edited_by, edited_at, reason, "
                "note_kind, note_title) VALUES (?, ?, ?, ?, ?, ?, {NOW}, ?, ?, ?)");
            if (!stmt)
            {
                return std::unexpected(stmt.error());
            }
            if (auto r = stmt->bind(1, *history_id); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = stmt->bind(2, entity_kind); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = stmt->bind(3, entity_id); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = stmt->bind(4, field_name); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = bind_text_or_null(*stmt, 5, old_value); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = bind_int_or_null(*stmt, 6, edited_by); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = bind_text_or_null(*stmt, 7, reason.value_or(std::string_view{})); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = bind_text_or_null(*stmt, 8, note_kind.value_or(std::string{})); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = bind_text_or_null(*stmt, 9, note_title.value_or(std::string{})); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = stmt->step(); !r)
            {
                return std::unexpected(r.error());
            }
            return {};
        }

        // Reads the single current value of one column, ahead of an edit
        // that's about to change it — record_edit_history's own caller-
        // side half. Empty string for both "column is NULL" and "no such
        // row" alike (the caller already knows the row exists by this
        // point in every call site).
        [[nodiscard]] std::expected<std::string, Error> read_current_value(
            Database& db, const char* sql, std::string_view id)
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
            auto row = stmt->step();
            if (!row)
            {
                return std::unexpected(row.error());
            }
            if (!*row)
            {
                return std::string{};
            }
            return stmt->column_text(0);
        }

        // The ONE place that says which
        // link can be removed -- a waits_on link, nothing else. Worded for
        // the agent/person that gets the refusal, like check_waits_on_links.
        [[nodiscard]] std::expected<void, Error> check_link_removable(const WorkLink& link)
        {
            if (link.relation == "waits_on")
            {
                return {};
            }
            return std::unexpected(Error{
                .code = kLinkNotRemovableRefusal,
                .message = "`" + link.relation + "` link to " + link.target_kind + " `" + link.target_id +
                           "` not removed: only a waits_on link can be removed (every other relation is append-only)"});
        }

        [[nodiscard]] std::string waits_on_link_absent_message(const WorkLink& link)
        {
            return "waits_on " + link.target_kind + " `" + link.target_id + "` not removed: this task has no such waits_on link";
        }

        // The ONE row-level removal, shared by update_task
        // (TaskUpdate::unlinks) and remove_task_link. The caller holds the
        // transaction and has already passed check_link_removable. Deletes
        // the task's exact waits_on row and, only when a row went, writes the
        // trail row (who, when, the removed target). false = the task carries
        // no such link; nothing was written. The target itself is not looked
        // at: a link to a deleted or no-longer-visible target stays removable.
        [[nodiscard]] std::expected<bool, Error> delete_task_waits_on_link(
            Database& db, std::string_view task_id, const WorkLink& link, std::optional<std::int64_t> edited_by)
        {
            auto stmt = Statement::create(
                db,
                "DELETE FROM work_link WHERE owner_kind = 'task' AND owner_id = ? AND target_kind = ? AND target_id = ? "
                "AND relation = 'waits_on'");
            if (!stmt)
            {
                return std::unexpected(stmt.error());
            }
            if (auto r = stmt->bind(1, task_id); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = stmt->bind(2, link.target_kind); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = stmt->bind(3, link.target_id); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = stmt->step(); !r)
            {
                return std::unexpected(r.error());
            }
            if (db.changes() <= 0)
            {
                return false;
            }
            if (auto r = record_edit_history(
                    db, "task", task_id, kWaitsOnRemovedField, link.target_kind + ":" + link.target_id, edited_by);
                !r)
            {
                return std::unexpected(r.error());
            }
            return true;
        }

        // Membership into a stage (update_plan / update_task / births): a
        // PASSED stage takes no new plan or task. An open or a planned
        // stage is fine — make this `status != "open"` to allow only the open
        // stage.
        [[nodiscard]] std::expected<void, Error> check_stage_accepts_binding(Database& db, std::string_view stage_id)
        {
            auto status = read_current_value(db, "SELECT status FROM goal_stage WHERE stage_id = ?", stage_id);
            if (!status)
            {
                return std::unexpected(status.error());
            }
            if (*status == "passed")
            {
                return std::unexpected(Error{.code = 0, .message = "stage has passed — reopen it or descope the plan"});
            }
            return {};
        }

        // A NEW goal binding (the goal is not the plan's/task's goal already)
        // to a frozen release is refused; descoping out is never checked here.
        [[nodiscard]] std::expected<void, Error> check_goal_accepts_member(
            Database& db, std::string_view goal_id, std::string_view current_goal_id)
        {
            if (goal_id.empty() || goal_id == current_goal_id)
            {
                return {};
            }
            auto status = read_current_value(db, "SELECT status FROM goal WHERE goal_id = ?", goal_id);
            if (!status)
            {
                return std::unexpected(status.error());
            }
            if (*status == "frozen")
            {
                return std::unexpected(Error{.code = 0, .message = "release is frozen — bind to the next release"});
            }
            return {};
        }

        // Re-parenting a task (update_task plan_id=<non-empty>) can change the
        // goal and stage it RESOLVES to without touching goal_id/stage_id (the
        // two fields the bind checks above already guard): a task with no own
        // override inherits both from its plan. Refuses when the effective
        // goal moves into a frozen release or the effective stage moves into a
        // passed stage. Own
        // overrides are taken as this update would leave them; a re-parent
        // that resolves to the same goal/stage as before binds nothing new.
        [[nodiscard]] std::expected<void, Error> check_task_reparent(
            Database& db, std::string_view task_id, std::string_view new_plan_id,
            const std::optional<std::string>& update_goal_id, const std::optional<std::string>& update_stage_id)
        {
            auto read_task = Statement::create(
                db,
                "SELECT COALESCE(t.goal_id, ''), COALESCE(t.stage_id, ''), COALESCE(t.plan_id, ''), "
                "COALESCE(p.goal_id, ''), COALESCE(p.stage_id, '') "
                "FROM task t LEFT JOIN plan p ON p.plan_id = t.plan_id WHERE t.task_id = ?");
            if (!read_task)
            {
                return std::unexpected(read_task.error());
            }
            if (auto r = read_task->bind(1, task_id); !r)
            {
                return std::unexpected(r.error());
            }
            auto task_row = read_task->step();
            if (!task_row)
            {
                return std::unexpected(task_row.error());
            }
            if (!*task_row)
            {
                return {}; // the caller reports the missing task
            }
            const std::string own_goal = read_task->column_text(0);
            const std::string own_stage = read_task->column_text(1);
            const std::string old_plan = read_task->column_text(2);
            const std::string old_plan_goal = read_task->column_text(3);
            const std::string old_plan_stage = read_task->column_text(4);
            if (old_plan == new_plan_id)
            {
                return {};
            }

            auto read_plan = Statement::create(
                db, "SELECT COALESCE(goal_id, ''), COALESCE(stage_id, '') FROM plan WHERE plan_id = ?");
            if (!read_plan)
            {
                return std::unexpected(read_plan.error());
            }
            if (auto r = read_plan->bind(1, new_plan_id); !r)
            {
                return std::unexpected(r.error());
            }
            auto plan_row = read_plan->step();
            if (!plan_row)
            {
                return std::unexpected(plan_row.error());
            }
            if (!*plan_row)
            {
                return {}; // the caller reports the missing plan
            }
            const std::string new_plan_goal = read_plan->column_text(0);
            const std::string new_plan_stage = read_plan->column_text(1);

            // The effective goal/stage before and after (the stage is a plan
            // default only while the task resolves to that plan's own goal).
            const std::string before_goal = own_goal.empty() ? old_plan_goal : own_goal;
            const std::string before_stage = !own_stage.empty() ? own_stage : (before_goal == old_plan_goal ? old_plan_stage : std::string{});
            const std::string after_own_goal = update_goal_id ? *update_goal_id : own_goal;
            const std::string after_own_stage = update_stage_id ? *update_stage_id : own_stage;
            const std::string after_goal = after_own_goal.empty() ? new_plan_goal : after_own_goal;
            const std::string after_stage =
                !after_own_stage.empty() ? after_own_stage : (after_goal == new_plan_goal ? new_plan_stage : std::string{});

            if (auto r = check_goal_accepts_member(db, after_goal, before_goal); !r)
            {
                return std::unexpected(r.error());
            }
            if (!after_stage.empty() && after_stage != before_stage)
            {
                if (auto r = check_stage_accepts_binding(db, after_stage); !r)
                {
                    return std::unexpected(r.error());
                }
            }
            return {};
        }

        // The one INSERT both create_plan and add_tasks share. `ordinal`
        // nullopt = parentless todo. Tasks are always born 'pending' —
        // see TaskDraft's own comment.
        [[nodiscard]] std::expected<std::string, Error> insert_task(
            Database& db,
            std::optional<std::string_view> plan_id,
            const TaskDraft& draft,
            std::optional<std::int64_t> ordinal,
            const WorkProvenance& provenance)
        {
            if (auto r = validate_priority(draft.priority); !r)
            {
                return std::unexpected(r.error());
            }
            if (draft.title.empty())
            {
                return std::unexpected(Error{.code = 0, .message = "a task needs a title"});
            }
            if (!draft.goal_id.empty())
            {
                auto goal_exists = row_exists(db, "SELECT 1 FROM goal WHERE goal_id = ?", draft.goal_id);
                if (!goal_exists)
                {
                    return std::unexpected(goal_exists.error());
                }
                if (!*goal_exists)
                {
                    return std::unexpected(Error{.code = 0, .message = "goal_id: no goal with id `" + draft.goal_id + "`"});
                }
                // A frozen release takes no new member
                // (overriding to the plan's own goal adds none).
                std::string plan_goal;
                if (plan_id)
                {
                    auto looked_up = plan_goal_id(db, *plan_id);
                    if (!looked_up)
                    {
                        return std::unexpected(looked_up.error());
                    }
                    plan_goal = *looked_up;
                }
                if (auto r = check_goal_accepts_member(db, draft.goal_id, plan_goal); !r)
                {
                    return std::unexpected(r.error());
                }
            }
            // Born already staged — validated against this
            // task's OWN resolved goal (its own override above if set,
            // else its owning plan's, if any).
            if (!draft.stage_id.empty())
            {
                std::string resolved_goal = draft.goal_id;
                if (resolved_goal.empty() && plan_id)
                {
                    auto looked_up = plan_goal_id(db, *plan_id);
                    if (!looked_up)
                    {
                        return std::unexpected(looked_up.error());
                    }
                    resolved_goal = *looked_up;
                }
                if (auto r = validate_stage_in_goal(db, draft.stage_id, resolved_goal); !r)
                {
                    return std::unexpected(r.error());
                }
                if (auto r = check_stage_accepts_binding(db, draft.stage_id); !r)
                {
                    return std::unexpected(r.error());
                }
            }

            auto task_id = generate_work_id(db);
            if (!task_id)
            {
                return std::unexpected(task_id.error());
            }

            auto insert = Statement::create(
                db,
                "INSERT INTO task (task_id, plan_id, workspace_id, repo_id, title, body, status, priority, ordinal, "
                "author_id, created_at, updated_at, closed_at, close_note, goal_id, stage_id) "
                "VALUES (?, ?, ?, ?, ?, ?, 'pending', ?, ?, ?, {NOW}, {NOW}, NULL, NULL, ?, ?)");
            if (!insert)
            {
                return std::unexpected(insert.error());
            }
            if (auto r = insert->bind(1, *task_id); !r)
            {
                return std::unexpected(r.error());
            }
            if (plan_id)
            {
                if (auto r = insert->bind(2, *plan_id); !r)
                {
                    return std::unexpected(r.error());
                }
            }
            else if (auto r = insert->bind_null(2); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = insert->bind(3, provenance.workspace_id); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = bind_int_or_null(*insert, 4, provenance.repo_id); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = insert->bind(5, draft.title); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = bind_text_or_null(*insert, 6, draft.body); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = insert->bind(7, static_cast<std::int64_t>(draft.priority)); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = bind_int_or_null(*insert, 8, ordinal); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = bind_int_or_null(*insert, 9, provenance.author_id); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = bind_text_or_null(*insert, 10, draft.goal_id); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = bind_text_or_null(*insert, 11, draft.stage_id); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = insert->step(); !r)
            {
                return std::unexpected(r.error());
            }

            if (auto r = insert_work_fts(db, "task", *task_id, draft.title, draft.body); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = insert_work_links(db, "task", *task_id, draft.links); !r)
            {
                return std::unexpected(r.error());
            }
            return *task_id;
        }

        [[nodiscard]] bool is_open_status(std::string_view status)
        {
            return status == "pending" || status == "in_progress" || status == "blocked";
        }

        // `deferred` = parked on purpose with a
        // reason. It is RESOLVED for every completion count and gate exactly like
        // `cancelled` (dropped from both the denominator and the numerator of a
        // stage/goal roll-up), but it is not dead -- it re-opens, and it stays
        // listed. Not an open status, so closed_at stays NULL for it.
        [[nodiscard]] bool is_excluded_from_roll_up(std::string_view status)
        {
            return status == "cancelled" || status == "deferred";
        }

        // The one INSERT create_plan and create_questions
        // share — questions are always born open, the tasks-born-pending
        // rule applied to rulings.
        [[nodiscard]] std::expected<std::string, Error> insert_question(
            Database& db,
            std::optional<std::string_view> plan_id,
            const QuestionDraft& draft,
            std::optional<std::int64_t> ordinal,
            const WorkProvenance& provenance)
        {
            if (auto r = validate_priority(draft.priority); !r)
            {
                return std::unexpected(r.error());
            }
            if (draft.title.empty())
            {
                return std::unexpected(Error{.code = 0, .message = "a question needs a title"});
            }
            if (draft.tier < 1 || draft.tier > 3)
            {
                return std::unexpected(Error{.code = 0, .message = "a question's tier is 1, 2 or 3"});
            }
            if (draft.tier_source != "asker" && draft.tier_source != "rule" && draft.tier_source != "human")
            {
                return std::unexpected(Error{.code = 0, .message = "a question's tier_source is asker, rule or human"});
            }

            auto question_id = generate_work_id(db);
            if (!question_id)
            {
                return std::unexpected(question_id.error());
            }
            auto insert = Statement::create(
                db,
                "INSERT INTO question (question_id, plan_id, workspace_id, repo_id, title, body, options_json, anchor, "
                "status, priority, ordinal, author_id, tier, tier_source, ruled_by_node, created_at, updated_at) "
                "VALUES (?, ?, ?, ?, ?, ?, ?, ?, 'open', ?, ?, ?, ?, ?, ?, {NOW}, {NOW})");
            if (!insert)
            {
                return std::unexpected(insert.error());
            }
            if (auto r = insert->bind(1, *question_id); !r)
            {
                return std::unexpected(r.error());
            }
            if (plan_id)
            {
                if (auto r = insert->bind(2, *plan_id); !r)
                {
                    return std::unexpected(r.error());
                }
            }
            else if (auto r = insert->bind_null(2); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = insert->bind(3, provenance.workspace_id); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = bind_int_or_null(*insert, 4, provenance.repo_id); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = insert->bind(5, draft.title); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = bind_text_or_null(*insert, 6, draft.body); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = bind_text_or_null(*insert, 7, draft.options_json); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = bind_text_or_null(*insert, 8, draft.anchor); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = insert->bind(9, static_cast<std::int64_t>(draft.priority)); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = bind_int_or_null(*insert, 10, ordinal); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = bind_int_or_null(*insert, 11, provenance.author_id); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = insert->bind(12, static_cast<std::int64_t>(draft.tier)); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = insert->bind(13, draft.tier_source); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = bind_text_or_null(*insert, 14, draft.ruled_by_node); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = insert->step(); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = insert_work_fts(db, "question", *question_id, draft.title, draft.body); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = insert_work_links(db, "question", *question_id, draft.links); !r)
            {
                return std::unexpected(r.error());
            }
            // The question's images, in the
            // caller's transaction (create_plan / create_questions hold one).
            if (auto r = insert_question_attachments(
                    db, *question_id, QuestionAttachmentSlot::Question, "", draft.attachments, provenance.author_id);
                !r)
            {
                return std::unexpected(r.error());
            }
            return *question_id;
        }

        [[nodiscard]] std::expected<QuestionRow, Error> read_question_row(Statement& stmt)
        {
            QuestionRow row{
                .question_id = stmt.column_text(0),
                .plan_id = stmt.column_text(1),
                .title = stmt.column_text(2),
                .body = stmt.column_text(3),
                .options_json = stmt.column_text(4),
                .anchor = stmt.column_text(5),
                .status = stmt.column_text(6),
                .priority = static_cast<int>(stmt.column_int64(7)),
                .answer = stmt.column_text(8),
                .chosen_option = std::nullopt,
                .answered_by = std::nullopt,
                .answered_at = stmt.column_text(11),
                .ordinal = std::nullopt,
                .workspace_id = stmt.column_int64(13),
                .links = {},
                .accepted_proposal_id = stmt.column_text(14),
                .proposals = {},
                .created_at = stmt.column_text(15),
                .updated_at = stmt.column_text(16),
            };
            if (!stmt.column_is_null(9))
            {
                row.chosen_option = stmt.column_int64(9);
            }
            if (!stmt.column_is_null(10))
            {
                row.answered_by = stmt.column_int64(10);
            }
            if (!stmt.column_is_null(12))
            {
                row.ordinal = stmt.column_int64(12);
            }
            row.tier = static_cast<int>(stmt.column_int64(17));
            row.tier_source = stmt.column_text(18);
            row.ruled_by_node = stmt.column_text(19);
            return row;
        }

        constexpr const char* kQuestionSelect =
            "SELECT question_id, COALESCE(plan_id, ''), title, COALESCE(body, ''), COALESCE(options_json, ''), "
            "COALESCE(anchor, ''), status, priority, COALESCE(answer, ''), chosen_option, answered_by, "
            "COALESCE(answered_at, ''), ordinal, workspace_id, COALESCE(accepted_proposal_id, ''), "
            "COALESCE(created_at, ''), COALESCE(updated_at, ''), tier, tier_source, COALESCE(ruled_by_node, '') FROM question ";

        // question_proposal's read shape, mirroring
        // read_question_row/kQuestionSelect's own pairing.
        [[nodiscard]] std::expected<ProposalRow, Error> read_proposal_row(Statement& stmt)
        {
            ProposalRow row{
                .proposal_id = stmt.column_text(0),
                .question_id = stmt.column_text(1),
                .body = stmt.column_text(2),
                .author_id = std::nullopt,
                .created_at = stmt.column_text(4),
            };
            if (!stmt.column_is_null(3))
            {
                row.author_id = stmt.column_int64(3);
            }
            return row;
        }

        constexpr const char* kProposalSelect =
            "SELECT proposal_id, question_id, body, author_id, COALESCE(created_at, '') FROM question_proposal ";

        // Shared SELECT list for PlanOverview — the counts subquery treats
        // only 'done' as progress (a cancelled task is not a completed
        // one; counting it would rebuild ContextStream's progress theater
        // with extra steps). `cancelled` rides alongside as its own
        // aggregate (not folded into `done`) so callers can tell "resolved"
        // (done + cancelled — a plan can legitimately finish with some
        // tasks closed for a reason rather than shipped) from "done"
        // without a second query — the UI's outcome-segmented progress bar
        // needs exactly this split.
        // The column list is shared by the board reads (kPlanOverviewSelect: counts
        // grouped over EVERY task) and by get_plan_overview (counts over ONE plan's tasks), so the two
        // cannot drift apart: read_plan_overview reads either.
        constexpr const char* kPlanOverviewColumns =
            "SELECT p.plan_id, p.title, COALESCE(p.summary, ''), p.status, COALESCE(p.superseded_by, ''), "
            "COALESCE(p.doc_path, ''), COALESCE(p.created_at, ''), COALESCE(p.updated_at, ''), "
            "COALESCE(t.total, 0), COALESCE(t.done, 0), p.workspace_id, p.repo_id, p.author_id, "
            "COALESCE(p.goal_id, ''), p.importance, COALESCE(t.cancelled, 0), COALESCE(p.stage_id, ''), "
            "COALESCE((SELECT oc.name FROM org_chart oc WHERE oc.chart_id = p.org_chart_id), ''), COALESCE(t.deferred, 0) ";
        constexpr const char* kPlanTaskCounts =
            "COUNT(*) AS total, "
            "SUM(CASE WHEN status = 'done' THEN 1 ELSE 0 END) AS done, "
            "SUM(CASE WHEN status = 'cancelled' THEN 1 ELSE 0 END) AS cancelled, "
            "SUM(CASE WHEN status = 'deferred' THEN 1 ELSE 0 END) AS deferred ";
        const std::string kPlanOverviewSelect = std::string(kPlanOverviewColumns) + "FROM plan p LEFT JOIN (SELECT plan_id, " +
            kPlanTaskCounts + "FROM task GROUP BY plan_id) t ON t.plan_id = p.plan_id ";

        [[nodiscard]] PlanOverview read_plan_overview(Statement& stmt)
        {
            PlanOverview plan{
                .plan_id = stmt.column_text(0),
                .title = stmt.column_text(1),
                .summary = stmt.column_text(2),
                .status = stmt.column_text(3),
                .superseded_by = stmt.column_text(4),
                .doc_path = stmt.column_text(5),
                .created_at = stmt.column_text(6),
                .updated_at = stmt.column_text(7),
                .task_total = stmt.column_int64(8),
                .task_done = stmt.column_int64(9),
                .workspace_id = stmt.column_int64(10),
                .repo_id = std::nullopt,
                .author_id = std::nullopt,
                .links = {},
            };
            if (!stmt.column_is_null(11))
            {
                plan.repo_id = stmt.column_int64(11);
            }
            if (!stmt.column_is_null(12))
            {
                plan.author_id = stmt.column_int64(12);
            }
            plan.goal_id = stmt.column_text(13);
            plan.importance = static_cast<int>(stmt.column_int64(14));
            plan.task_cancelled = stmt.column_int64(15);
            plan.stage_id = stmt.column_text(16);
            plan.organisation = stmt.column_text(17);
            plan.task_deferred = stmt.column_int64(18);
            return plan;
        }

        // The plan's open questions, "; "-joined
        // (first 5 by ordinal) — empty when none. update_plan's `done`
        // refusal and update_task's auto-close
        // share this one definition of "the plan still has unruled
        // questions".
        [[nodiscard]] std::expected<std::string, Error> open_question_titles(Database& db, std::string_view plan_id)
        {
            auto open = Statement::create(
                db, "SELECT title FROM question WHERE plan_id = ? AND status = 'open' ORDER BY ordinal LIMIT 5");
            if (!open)
            {
                return std::unexpected(open.error());
            }
            if (auto r = open->bind(1, plan_id); !r)
            {
                return std::unexpected(r.error());
            }
            std::string blockers;
            while (true)
            {
                auto row = open->step();
                if (!row)
                {
                    return std::unexpected(row.error());
                }
                if (!*row)
                {
                    break;
                }
                blockers += (blockers.empty() ? "" : "; ") + open->column_text(0);
            }
            return blockers;
        }

        // Plan auto-close: called by
        // update_task, inside its transaction, after a status write that
        // closed the task (done/cancelled). When that leaves the task's plan
        // with no open task AND no open question, the plan itself becomes
        // `done` in the same transaction, with the status edit-history row
        // update_plan would have written plus a plan note. Only an
        // active plan is touched (draft is promoted by the tool layer;
        // done/superseded/abandoned are left alone),
        // and nothing ever auto-REOPENS a plan — reopening a task leaves
        // the plan's status as it is.
        [[nodiscard]] std::expected<void, Error> auto_close_plan_if_complete(
            Database& db, std::string_view task_id, std::optional<std::int64_t> edited_by)
        {
            auto plan_id = read_current_value(db, "SELECT COALESCE(plan_id, '') FROM task WHERE task_id = ?", task_id);
            if (!plan_id)
            {
                return std::unexpected(plan_id.error());
            }
            if (plan_id->empty())
            {
                return {}; // a loose todo has no plan to close
            }
            auto plan_status = read_current_value(db, "SELECT status FROM plan WHERE plan_id = ?", *plan_id);
            if (!plan_status)
            {
                return std::unexpected(plan_status.error());
            }
            // Only an ACTIVE plan: a draft plan's first close is the tool
            // layer's draft->active auto-promotion, and
            // done/superseded/abandoned plans are left exactly as they are.
            if (*plan_status != "active")
            {
                return {};
            }
            auto open_tasks = read_current_value(
                db, "SELECT CAST(COUNT(*) AS TEXT) FROM task WHERE plan_id = ? AND status IN ('pending', 'in_progress', 'blocked')",
                *plan_id);
            if (!open_tasks)
            {
                return std::unexpected(open_tasks.error());
            }
            if (*open_tasks != "0")
            {
                return {};
            }
            auto blockers = open_question_titles(db, *plan_id);
            if (!blockers)
            {
                return std::unexpected(blockers.error());
            }
            if (!blockers->empty())
            {
                return {};
            }

            if (auto r = record_edit_history(db, "plan", *plan_id, "status", *plan_status, edited_by); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = record_edit_history(db, "plan", *plan_id, "note", "", edited_by, "auto-closed: last task closed"); !r)
            {
                return std::unexpected(r.error());
            }
            auto close = Statement::create(
                db, "UPDATE plan SET status = 'done', updated_at = {NOW} WHERE plan_id = ?");
            if (!close)
            {
                return std::unexpected(close.error());
            }
            if (auto r = close->bind(1, *plan_id); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = close->step(); !r)
            {
                return std::unexpected(r.error());
            }
            return {};
        }

        [[nodiscard]] std::expected<void, Error> touch_plan_updated_at(Database& db, std::string_view plan_id)
        {
            auto stmt = Statement::create(db, "UPDATE plan SET updated_at = {NOW} WHERE plan_id = ?");
            if (!stmt)
            {
                return std::unexpected(stmt.error());
            }
            if (auto r = stmt->bind(1, plan_id); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = stmt->step(); !r)
            {
                return std::unexpected(r.error());
            }
            return {};
        }

        // Re-parents a question INSIDE the caller's transaction.
        // `new_plan_id` "" = loose. Any status. A plan of another workspace than the question's is refused.
        // The OLD plan (field "plan") lands in the edit trail; the question gets the next ordinal of the new plan
        // (loose = none). Same plan = no write. Nothing else on the row changes.
        [[nodiscard]] std::expected<void, Error> move_question_to_plan(
            Database& db, std::string_view question_id, std::string_view new_plan_id, std::optional<std::int64_t> edited_by)
        {
            auto old_plan = read_current_value(db, "SELECT COALESCE(plan_id, '') FROM question WHERE question_id = ?", question_id);
            if (!old_plan)
            {
                return std::unexpected(old_plan.error());
            }
            if (*old_plan == new_plan_id)
            {
                return {};
            }
            std::optional<std::int64_t> next_ordinal;
            if (!new_plan_id.empty())
            {
                auto plan_workspace = read_current_value(db, "SELECT CAST(workspace_id AS TEXT) FROM plan WHERE plan_id = ?", new_plan_id);
                if (!plan_workspace)
                {
                    return std::unexpected(plan_workspace.error());
                }
                if (plan_workspace->empty())
                {
                    return std::unexpected(Error{.code = 0, .message = "plan_id: no plan with id `" + std::string(new_plan_id) + "`"});
                }
                auto question_workspace = read_current_value(db, "SELECT CAST(workspace_id AS TEXT) FROM question WHERE question_id = ?", question_id);
                if (!question_workspace)
                {
                    return std::unexpected(question_workspace.error());
                }
                if (*plan_workspace != *question_workspace)
                {
                    return std::unexpected(Error{.code = 0,
                        .message = "plan_id: plan `" + std::string(new_plan_id) + "` belongs to another workspace than the question"});
                }
                auto max_ordinal = Statement::create(db, "SELECT COALESCE(MAX(ordinal) + 1, 0) FROM question WHERE plan_id = ?");
                if (!max_ordinal)
                {
                    return std::unexpected(max_ordinal.error());
                }
                if (auto r = max_ordinal->bind(1, new_plan_id); !r)
                {
                    return std::unexpected(r.error());
                }
                auto row = max_ordinal->step();
                if (!row)
                {
                    return std::unexpected(row.error());
                }
                next_ordinal = max_ordinal->column_int64(0);
            }
            if (auto r = record_edit_history(db, "question", question_id, "plan", *old_plan, edited_by); !r)
            {
                return std::unexpected(r.error());
            }
            auto stmt = Statement::create(db, "UPDATE question SET plan_id = ?, ordinal = ?, updated_at = {NOW} WHERE question_id = ?");
            if (!stmt)
            {
                return std::unexpected(stmt.error());
            }
            if (auto r = bind_text_or_null(*stmt, 1, new_plan_id); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = bind_int_or_null(*stmt, 2, next_ordinal); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = stmt->bind(3, question_id); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = stmt->step(); !r)
            {
                return std::unexpected(r.error());
            }
            for (const std::string_view plan : {std::string_view(*old_plan), new_plan_id})
            {
                if (!plan.empty())
                {
                    if (auto r = touch_plan_updated_at(db, plan); !r)
                    {
                        return std::unexpected(r.error());
                    }
                }
            }
            return {};
        }

        // per-goal plan/loose-task contribution, one pass over
        // the workspace's plans and tasks. Shared by list_goals (the
        // counts) and update_goal's reached-refusal (the open_blockers).
        // The same pass also records each goal's
        // member plan ids (questions_closed) and keys the same subset math
        // on the resolved STAGE (the stage gates) — see ContributionScan.
        struct GoalContribution
        {
            std::int64_t plan_total = 0;
            std::int64_t plan_done = 0;
            std::int64_t loose_task_total = 0;
            std::int64_t loose_task_done = 0;
            // Titles still blocking this goal from being reached (an
            // unsplit open member, or a split plan with open tasks in
            // THIS goal's own subset) — capped at 5, matching the
            // pre-doc-38 blocker message's own LIMIT.
            std::vector<std::string> open_blockers;
            std::int64_t open_count = 0;       // every open member, uncapped
            std::vector<std::string> plan_ids; // every plan counted above
        };

        struct ContributionScan
        {
            std::unordered_map<std::string, GoalContribution> goals;
            std::unordered_map<std::string, WorkScopeMembers> stages;
        };

        [[nodiscard]] WorkScopeMembers members_of(const GoalContribution& contribution)
        {
            return WorkScopeMembers{
                .plan_total = contribution.plan_total,
                .plan_done = contribution.plan_done,
                .open_count = contribution.open_count,
                .plan_ids = contribution.plan_ids,
                .open_titles = contribution.open_blockers,
            };
        }

        // One plan's share in one scope (a goal or a stage): counted, done,
        // or still open (the open ones block, capped titles + full count).
        template <typename Scope>
        void count_member(Scope& scope, const std::string& plan_id, const std::string& title, bool done, bool open,
                          std::vector<std::string>& titles)
        {
            scope.plan_total += 1;
            scope.plan_ids.push_back(plan_id);
            if (done)
            {
                scope.plan_done += 1;
            }
            if (open)
            {
                scope.open_count += 1;
                if (titles.size() < 5)
                {
                    titles.push_back(title);
                }
            }
        }

        [[nodiscard]] std::expected<ContributionScan, Error> compute_goal_contributions(Database& db, std::int64_t workspace_id)
        {
            struct TaskRow
            {
                std::string goal_id;  // empty = inherits the plan's default
                std::string stage_id; // empty = inherits the plan's default (while in the plan's goal)
                std::string status;
            };
            std::unordered_map<std::string, std::vector<TaskRow>> tasks_by_plan;

            auto task_stmt = Statement::create(
                db,
                "SELECT plan_id, COALESCE(goal_id, ''), COALESCE(stage_id, ''), status FROM task WHERE workspace_id = ? AND plan_id IS NOT NULL");
            if (!task_stmt)
            {
                return std::unexpected(task_stmt.error());
            }
            if (auto r = task_stmt->bind(1, workspace_id); !r)
            {
                return std::unexpected(r.error());
            }
            while (true)
            {
                auto row = task_stmt->step();
                if (!row)
                {
                    return std::unexpected(row.error());
                }
                if (!*row)
                {
                    break;
                }
                tasks_by_plan[task_stmt->column_text(0)].push_back(
                    TaskRow{.goal_id = task_stmt->column_text(1), .stage_id = task_stmt->column_text(2), .status = task_stmt->column_text(3)});
            }

            ContributionScan scan;
            auto& out = scan.goals;

            auto plan_stmt = Statement::create(
                db,
                "SELECT plan_id, COALESCE(goal_id, ''), status, title, COALESCE(stage_id, '') FROM plan WHERE workspace_id = ?");
            if (!plan_stmt)
            {
                return std::unexpected(plan_stmt.error());
            }
            if (auto r = plan_stmt->bind(1, workspace_id); !r)
            {
                return std::unexpected(r.error());
            }
            while (true)
            {
                auto row = plan_stmt->step();
                if (!row)
                {
                    return std::unexpected(row.error());
                }
                if (!*row)
                {
                    break;
                }
                const std::string plan_id = plan_stmt->column_text(0);
                const std::string plan_goal_id = plan_stmt->column_text(1);
                const std::string plan_status = plan_stmt->column_text(2);
                const std::string plan_title = plan_stmt->column_text(3);
                const std::string plan_stage_id = plan_stmt->column_text(4);
                const bool plan_open = plan_status == "draft" || plan_status == "active";

                static const std::vector<TaskRow> kNoTasks;
                auto found_tasks = tasks_by_plan.find(plan_id);
                const std::vector<TaskRow>& tasks = found_tasks != tasks_by_plan.end() ? found_tasks->second : kNoTasks;

                // ---- the stage half (v101): a task's resolved stage is its
                // own override, else the plan's default while the task still
                // resolves to the plan's goal. The plan is "stage-split" when
                // some task resolves elsewhere; otherwise it counts in its
                // own stage via plan.status, exactly like an unsplit goal
                // member below.
                std::vector<std::string> resolved_stages;
                resolved_stages.reserve(tasks.size());
                bool stage_split = false;
                for (const auto& t : tasks)
                {
                    const std::string& resolved_goal = t.goal_id.empty() ? plan_goal_id : t.goal_id;
                    std::string resolved_stage = !t.stage_id.empty() ? t.stage_id : (resolved_goal == plan_goal_id ? plan_stage_id : std::string{});
                    stage_split = stage_split || resolved_stage != plan_stage_id;
                    resolved_stages.push_back(std::move(resolved_stage));
                }
                if (!stage_split)
                {
                    if (!plan_stage_id.empty())
                    {
                        auto& stage = scan.stages[plan_stage_id];
                        count_member(stage, plan_id, plan_title, plan_status == "done", plan_open, stage.open_titles);
                    }
                }
                else
                {
                    std::vector<std::string> touched_stages;
                    for (const auto& resolved : resolved_stages)
                    {
                        if (!resolved.empty() && std::find(touched_stages.begin(), touched_stages.end(), resolved) == touched_stages.end())
                        {
                            touched_stages.push_back(resolved);
                        }
                    }
                    for (const auto& stage_id : touched_stages)
                    {
                        std::int64_t subset_total = 0;
                        std::int64_t subset_done = 0;
                        for (std::size_t i = 0; i < tasks.size(); ++i)
                        {
                            if (resolved_stages[i] != stage_id || is_excluded_from_roll_up(tasks[i].status))
                            {
                                continue; // cancelled/deferred excluded from both denominator and numerator
                            }
                            subset_total += 1;
                            if (tasks[i].status == "done")
                            {
                                subset_done += 1;
                            }
                        }
                        if (subset_total == 0)
                        {
                            continue; // emptied subset — drop this plan from THIS stage's counts entirely
                        }
                        auto& stage = scan.stages[stage_id];
                        count_member(stage, plan_id, plan_title, subset_done == subset_total, subset_done != subset_total, stage.open_titles);
                    }
                }

                // ---- the goal half (unchanged math) ----
                const bool split =
                    std::any_of(tasks.begin(), tasks.end(), [](const TaskRow& t) { return !t.goal_id.empty(); });

                if (!split)
                {
                    // Unsplit: this plan touches at most its own default
                    // goal, done via plan.status exactly as before task-
                    // level ownership existed.
                    if (plan_goal_id.empty())
                    {
                        continue;
                    }
                    auto& contribution = out[plan_goal_id];
                    count_member(contribution, plan_id, plan_title, plan_status == "done", plan_open, contribution.open_blockers);
                    continue;
                }

                // Split: every goal this plan touches is either its own
                // default (if some task still inherits it) or an explicit
                // override target.
                std::vector<std::string> touched_goals;
                bool any_inherits_default = false;
                for (const auto& t : tasks)
                {
                    if (t.goal_id.empty())
                    {
                        any_inherits_default = true;
                    }
                    else if (std::find(touched_goals.begin(), touched_goals.end(), t.goal_id) == touched_goals.end())
                    {
                        touched_goals.push_back(t.goal_id);
                    }
                }
                if (any_inherits_default && !plan_goal_id.empty() &&
                    std::find(touched_goals.begin(), touched_goals.end(), plan_goal_id) == touched_goals.end())
                {
                    touched_goals.push_back(plan_goal_id);
                }

                for (const auto& goal_id : touched_goals)
                {
                    std::int64_t subset_total = 0;
                    std::int64_t subset_done = 0;
                    bool subset_has_open = false;
                    for (const auto& t : tasks)
                    {
                        const std::string& resolved = t.goal_id.empty() ? plan_goal_id : t.goal_id;
                        if (resolved != goal_id || is_excluded_from_roll_up(t.status))
                        {
                            continue; // cancelled/deferred excluded from both denominator and numerator
                        }
                        subset_total += 1;
                        if (t.status == "done")
                        {
                            subset_done += 1;
                        }
                        else
                        {
                            subset_has_open = true;
                        }
                    }
                    if (subset_total == 0)
                    {
                        continue; // emptied subset — drop this plan from THIS goal's counts entirely
                    }
                    auto& contribution = out[goal_id];
                    count_member(contribution, plan_id, plan_title, subset_done == subset_total, subset_has_open, contribution.open_blockers);
                }
            }

            // Parentless todos with their own goal_id — the separate
            // loose-task line, never folded into plan_total/plan_done
            // (the loose-work convention).
            auto loose_stmt = Statement::create(
                db,
                "SELECT goal_id, status FROM task WHERE workspace_id = ? AND plan_id IS NULL AND goal_id IS NOT NULL");
            if (!loose_stmt)
            {
                return std::unexpected(loose_stmt.error());
            }
            if (auto r = loose_stmt->bind(1, workspace_id); !r)
            {
                return std::unexpected(r.error());
            }
            while (true)
            {
                auto row = loose_stmt->step();
                if (!row)
                {
                    return std::unexpected(row.error());
                }
                if (!*row)
                {
                    break;
                }
                const std::string status = loose_stmt->column_text(1);
                if (is_excluded_from_roll_up(status))
                {
                    continue;
                }
                auto& contribution = out[loose_stmt->column_text(0)];
                contribution.loose_task_total += 1;
                if (status == "done")
                {
                    contribution.loose_task_done += 1;
                }
            }

            return scan;
        }

        // ---- v101 release / stage lifecycle helpers ----

        // A stage's display name in a refusal: its title and, for an ordered
        // stage, its ordinal.
        [[nodiscard]] std::string stage_label(const std::string& title, const std::optional<std::int64_t>& ordinal)
        {
            return "'" + title + "'" + (ordinal ? " (stage " + std::to_string(*ordinal) + ")" : std::string(" (lane)"));
        }

        // An ordinal as the edit-history trail
        // writes it — the number, or 'lane' for NULL.
        [[nodiscard]] std::string ordinal_text(const std::optional<std::int64_t>& ordinal)
        {
            return ordinal ? std::to_string(*ordinal) : std::string("lane");
        }

        // The 'ordinal' trail row: old_value the old number (or 'lane'),
        // reason "<old> → <new>" so a reader sees both ends.
        [[nodiscard]] std::expected<void, Error> record_ordinal_edit(
            Database& db, std::string_view stage_id, const std::optional<std::int64_t>& from, const std::optional<std::int64_t>& to,
            std::optional<std::int64_t> edited_by)
        {
            const std::string reason = ordinal_text(from) + " → " + ordinal_text(to);
            return record_edit_history(db, "stage", stage_id, "ordinal", ordinal_text(from), edited_by, std::optional<std::string_view>(reason));
        }

        // The planned→open rule, shared by update_goal_stage and a stage born
        // open: the parent goal is current or frozen; an ordered stage needs
        // every lower-ordinal stage passed and no other ordered stage open. A
        // lane (ordinal NULL) needs only the goal open. `self_stage_id` is
        // the stage being opened (empty at birth — it has no row yet).
        [[nodiscard]] std::expected<void, Error> check_stage_can_open(
            Database& db, std::string_view goal_id, std::string_view self_stage_id, const std::optional<std::int64_t>& ordinal)
        {
            auto goal = Statement::create(db, "SELECT status, title FROM goal WHERE goal_id = ?");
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
                return std::unexpected(Error{.code = 0, .message = "goal_id: no goal with id `" + std::string(goal_id) + "`"});
            }
            const std::string goal_status = goal->column_text(0);
            if (goal_status != "current" && goal_status != "frozen")
            {
                return std::unexpected(Error{
                    .code = 0,
                    .message = "a stage opens only inside an open release — goal '" + goal->column_text(1) + "' is " + goal_status +
                        " (set it current first)"});
            }
            if (!ordinal)
            {
                return {}; // a lane needs only the release open
            }
            auto siblings = Statement::create(
                db, "SELECT stage_id, title, ordinal, status FROM goal_stage WHERE goal_id = ? AND ordinal IS NOT NULL AND stage_id <> ? "
                             "ORDER BY ordinal, created_at, stage_id");
            if (!siblings)
            {
                return std::unexpected(siblings.error());
            }
            if (auto r = siblings->bind(1, goal_id); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = siblings->bind(2, self_stage_id); !r)
            {
                return std::unexpected(r.error());
            }
            // Two passes so the refusal is deterministic when several siblings
            // block: an open ordered stage is named first (it is the one to
            // pass), then the lowest unpassed earlier stage.
            struct Sibling
            {
                std::string title;
                std::int64_t ordinal = 0;
                std::string status;
            };
            std::vector<Sibling> ordered;
            while (true)
            {
                auto row = siblings->step();
                if (!row)
                {
                    return std::unexpected(row.error());
                }
                if (!*row)
                {
                    break;
                }
                ordered.push_back(Sibling{.title = siblings->column_text(1), .ordinal = siblings->column_int64(2), .status = siblings->column_text(3)});
            }
            for (const auto& sibling : ordered)
            {
                if (sibling.status == "open")
                {
                    return std::unexpected(Error{
                        .code = 0,
                        .message = "stage " + stage_label(sibling.title, sibling.ordinal) +
                            " is already open — one ordered stage at a time; pass it first (lanes may open beside it)"});
                }
            }
            for (const auto& sibling : ordered)
            {
                if (sibling.ordinal < *ordinal && sibling.status != "passed")
                {
                    return std::unexpected(Error{
                        .code = 0,
                        .message = "stage " + stage_label(sibling.title, sibling.ordinal) + " has not passed (" + sibling.status +
                            ") — a later stage opens only after every earlier one passed"});
                }
            }
            return {};
        }

        // A task's current resolved goal (its own override, else its plan's).
        [[nodiscard]] std::expected<std::string, Error> task_resolved_goal(Database& db, std::string_view task_id)
        {
            return read_current_value(
                db, "SELECT COALESCE(t.goal_id, p.goal_id, '') FROM task t LEFT JOIN plan p ON p.plan_id = t.plan_id WHERE t.task_id = ?",
                task_id);
        }

        // Fills a stage row's derived read fields: gates, the approval, the
        // member plans, the landed changes, and the red-after-pass flag.
        [[nodiscard]] std::expected<void, Error> evaluate_stage(Database& db, GoalStageRow& stage, const WorkScopeMembers& members)
        {
            auto gates = compute_stage_gates(db, stage.stage_id, members);
            if (!gates)
            {
                return std::unexpected(gates.error());
            }
            stage.gates = std::move(*gates);
            auto approval = find_maintainer_approval(db, "stage", stage.stage_id);
            if (!approval)
            {
                return std::unexpected(approval.error());
            }
            stage.review = {};
            if (*approval)
            {
                stage.review.approved = true;
                stage.review.by = (*approval)->reviewer_id;
                stage.review.at = (*approval)->created_at;
            }
            stage.plans.done = members.plan_done;
            stage.plans.total = members.plan_total;
            stage.plans.open_titles = members.open_titles;
            auto changes = list_changes_by_stage(db, stage.stage_id);
            if (!changes)
            {
                return std::unexpected(changes.error());
            }
            stage.landed.clear();
            for (auto& change : *changes)
            {
                if (change.status == "landed")
                {
                    stage.landed.push_back(std::move(change));
                }
            }
            stage.red_after_pass = !stage.passed_at.empty() &&
                std::any_of(stage.gates.begin(), stage.gates.end(), [](const GoalGateState& g) { return !gate_state_passes(g.state); });
            return {};
        }

        // "title (state: detail)" for every gate that does not pass.
        [[nodiscard]] std::vector<std::string> failing_gates(const std::vector<GoalGateState>& gates, std::string_view skip_kind = {})
        {
            std::vector<std::string> out;
            for (const auto& gate : gates)
            {
                if (!gate_state_passes(gate.state) && gate.kind != skip_kind)
                {
                    out.push_back("gate '" + gate.title + "' is " + gate.state + " (" + gate.detail + ")");
                }
            }
            return out;
        }

        [[nodiscard]] std::string join_reasons(const std::vector<std::string>& reasons)
        {
            std::string out;
            for (const auto& reason : reasons)
            {
                out += (out.empty() ? "" : "; ") + reason;
            }
            return out;
        }

        constexpr std::string_view kStageSelect =
            "SELECT stage_id, goal_id, title, ordinal, status, COALESCE(created_at, ''), COALESCE(updated_at, ''), "
            "COALESCE(closed_at, ''), COALESCE(close_note, ''), COALESCE(opened_at, ''), COALESCE(passed_at, ''), COALESCE(body, '') FROM goal_stage ";

        [[nodiscard]] GoalStageRow read_stage_row(Statement& stmt)
        {
            GoalStageRow stage{
                .stage_id = stmt.column_text(0),
                .goal_id = stmt.column_text(1),
                .title = stmt.column_text(2),
                .ordinal = std::nullopt,
                .status = stmt.column_text(4),
                .created_at = stmt.column_text(5),
                .updated_at = stmt.column_text(6),
                .closed_at = stmt.column_text(7),
                .close_note = stmt.column_text(8),
                .opened_at = stmt.column_text(9),
                .passed_at = stmt.column_text(10),
                .body = stmt.column_text(11),
            };
            if (!stmt.column_is_null(3))
            {
                stage.ordinal = stmt.column_int64(3);
            }
            return stage;
        }

        // The stored rows only (no derived fields) — what the transitions read.
        [[nodiscard]] std::expected<std::vector<GoalStageRow>, Error> read_goal_stages(Database& db, std::string_view goal_id)
        {
            // NULLS LAST (see list_goal_stages' own header comment): SQLite
            // sorts NULL first by default in ASC order, so the boolean
            // "is this ordinal NULL" sorts before ordinal itself flips that.
            auto stmt = Statement::create(
                db, std::string(kStageSelect) + "WHERE goal_id = ? ORDER BY (ordinal IS NULL), ordinal, created_at, stage_id");
            if (!stmt)
            {
                return std::unexpected(stmt.error());
            }
            if (auto r = stmt->bind(1, goal_id); !r)
            {
                return std::unexpected(r.error());
            }
            std::vector<GoalStageRow> out;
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
                out.push_back(read_stage_row(*stmt));
            }
            return out;
        }

        [[nodiscard]] std::expected<std::optional<GoalStageRow>, Error> read_goal_stage(Database& db, std::string_view stage_id)
        {
            auto stmt = Statement::create(db, std::string(kStageSelect) + "WHERE stage_id = ?");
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
                return std::optional<GoalStageRow>{};
            }
            return std::optional<GoalStageRow>{read_stage_row(*stmt)};
        }

        [[nodiscard]] std::expected<std::int64_t, Error> goal_workspace_id(Database& db, std::string_view goal_id)
        {
            auto stmt = Statement::create(db, "SELECT workspace_id FROM goal WHERE goal_id = ?");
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
            if (!*row)
            {
                return std::unexpected(Error{.code = 0, .message = "goal_id: no goal with id `" + std::string(goal_id) + "`"});
            }
            return stmt->column_int64(0);
        }

        [[nodiscard]] WorkMembership membership_of(const ContributionScan& scan)
        {
            WorkMembership out;
            for (const auto& [goal_id, contribution] : scan.goals)
            {
                out.goals.emplace(goal_id, members_of(contribution));
            }
            out.stages = scan.stages;
            return out;
        }

        [[nodiscard]] const WorkScopeMembers& members_or_empty(
            const std::unordered_map<std::string, WorkScopeMembers>& map, const std::string& id)
        {
            static const WorkScopeMembers kNone;
            auto found = map.find(id);
            return found != map.end() ? found->second : kNone;
        }

        // Stored stages of a goal with every derived field filled.
        [[nodiscard]] std::expected<std::vector<GoalStageRow>, Error> evaluated_goal_stages(
            Database& db, std::string_view goal_id, const WorkMembership& membership)
        {
            auto stages = read_goal_stages(db, goal_id);
            if (!stages)
            {
                return std::unexpected(stages.error());
            }
            for (auto& stage : *stages)
            {
                if (auto r = evaluate_stage(db, stage, members_or_empty(membership.stages, stage.stage_id)); !r)
                {
                    return std::unexpected(r.error());
                }
            }
            return stages;
        }

        // The synthesized roll-up row for one stage.
        [[nodiscard]] GoalOverview::StagePassed stage_passed_state(const GoalStageRow& stage)
        {
            GoalOverview::StagePassed out{.stage_id = stage.stage_id, .title = stage.title};
            if (stage.status != "passed")
            {
                out.state = "red";
                out.detail = "stage " + stage_label(stage.title, stage.ordinal) + " is " + stage.status;
            }
            else if (stage.red_after_pass)
            {
                out.state = "red";
                out.detail = "stage " + stage_label(stage.title, stage.ordinal) + " passed but is red after pass";
            }
            else
            {
                out.state = "green";
                out.detail = "stage " + stage_label(stage.title, stage.ordinal) + " passed " + stage.passed_at;
            }
            return out;
        }

        // The first kNotePreviewChars UTF-8 characters of a note (code
        // points, not bytes), with an ellipsis when something was cut.
        [[nodiscard]] std::string note_preview(const std::string& note)
        {
            std::size_t chars = 0;
            std::size_t i = 0;
            while (i < note.size())
            {
                if ((static_cast<unsigned char>(note[i]) & 0xC0) != 0x80)
                {
                    if (chars == kNotePreviewChars)
                    {
                        return note.substr(0, i) + "\xE2\x80\xA6";
                    }
                    ++chars;
                }
                ++i;
            }
            return note;
        }

        // v135: columns `first` and `first + 1` of a
        // work_edit_history read are note_kind and note_title; NULL stays nullopt.
        void read_note_type(Statement& stmt, int first, EditHistoryEntry& entry)
        {
            if (!stmt.column_is_null(first))
            {
                entry.note_kind = stmt.column_text(first);
            }
            if (!stmt.column_is_null(first + 1))
            {
                entry.note_title = stmt.column_text(first + 1);
            }
        }

        // The UTF-8 code points of `text`.
        [[nodiscard]] std::size_t utf8_chars(std::string_view text)
        {
            std::size_t chars = 0;
            for (const char c : text)
            {
                if ((static_cast<unsigned char>(c) & 0xC0) != 0x80)
                {
                    ++chars;
                }
            }
            return chars;
        }

        // A typed note needs a note: note_kind / note_title without a non-empty
        // person/agent note (an attestation line is not one) are refused.
        [[nodiscard]] std::expected<void, Error> check_note_type_rides_on_note(
            std::string_view who, const std::optional<std::string>& note, bool note_is_attestation,
            const std::optional<std::string>& note_kind, const std::optional<std::string>& note_title)
        {
            if (!note_kind && !note_title)
            {
                return {};
            }
            if (!note || note->empty() || note_is_attestation)
            {
                return std::unexpected(Error{.code = 0,
                    .message = std::string(who) + ": note_kind / note_title describe a note -- pass a non-empty note with them"});
            }
            return validate_note_type(note_kind, note_title);
        }
    } // namespace

    std::expected<void, Error> validate_note_type(const std::optional<std::string>& note_kind, const std::optional<std::string>& note_title)
    {
        if (note_kind && std::find(kNoteKinds.begin(), kNoteKinds.end(), std::string_view(*note_kind)) == kNoteKinds.end())
        {
            std::string kinds;
            for (const auto kind : kNoteKinds)
            {
                kinds += kinds.empty() ? "" : " | ";
                kinds += kind;
            }
            return std::unexpected(Error{.code = 0, .message = "note kind \"" + *note_kind + "\" is not one of: " + kinds});
        }
        if (note_title)
        {
            if (note_title->empty())
            {
                return std::unexpected(Error{.code = 0, .message = "note title is empty -- leave it out, or write the headline"});
            }
            if (note_title->find_first_of("\r\n") != std::string::npos)
            {
                return std::unexpected(Error{.code = 0, .message = "note title is one line -- it may not contain a line break"});
            }
            if (const auto chars = utf8_chars(*note_title); chars > kNoteTitleMaxChars)
            {
                return std::unexpected(Error{.code = 0,
                    .message = "note title is " + std::to_string(chars) + " characters -- at most " +
                               std::to_string(kNoteTitleMaxChars) + " allowed"});
            }
        }
        return {};
    }

    std::expected<std::vector<EditHistoryEntry>, Error> list_edit_history(
        Database& db, std::string_view entity_kind, std::string_view entity_id)
    {
        return list_edit_history(db, entity_kind, entity_id, std::string_view{});
    }

    std::expected<std::vector<EditHistoryEntry>, Error> list_edit_history(
        Database& db, std::string_view entity_kind, std::string_view entity_id, std::string_view exclude_field)
    {
        // The exclusion clause only when there is something to exclude: an
        // empty string_view's data() may be null, which Statement::bind
        // hands to sqlite3_bind_text as SQL NULL -- `field_name <> NULL`
        // would then match no row at all.
        const bool excluding = !exclude_field.empty();
        auto stmt = Statement::create(
            db,
            excluding ? "SELECT field_name, COALESCE(old_value, ''), edited_by, COALESCE(edited_at, ''), reason, note_kind, note_title FROM work_edit_history "
                        "WHERE entity_kind = ? AND entity_id = ? AND field_name <> ? ORDER BY edited_at, {SEQ}"
                      : "SELECT field_name, COALESCE(old_value, ''), edited_by, COALESCE(edited_at, ''), reason, note_kind, note_title FROM work_edit_history "
                        "WHERE entity_kind = ? AND entity_id = ? ORDER BY edited_at, {SEQ}");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = stmt->bind(1, entity_kind); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = stmt->bind(2, entity_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (excluding)
        {
            if (auto r = stmt->bind(3, exclude_field); !r)
            {
                return std::unexpected(r.error());
            }
        }
        std::vector<EditHistoryEntry> out;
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
            EditHistoryEntry entry{
                .entity_kind = std::string(entity_kind),
                .entity_id = std::string(entity_id),
                .field_name = stmt->column_text(0),
                .old_value = stmt->column_text(1),
                .edited_by = std::nullopt,
                .edited_at = stmt->column_text(3),
                .reason = std::nullopt,
            };
            if (!stmt->column_is_null(2))
            {
                entry.edited_by = stmt->column_int64(2);
            }
            if (!stmt->column_is_null(4))
            {
                entry.reason = stmt->column_text(4);
            }
            read_note_type(*stmt, 5, entry);
            out.push_back(std::move(entry));
        }
        return out;
    }

    namespace
    {
        // list_plans/list_tasks must not
        // read each row's links and edit trail with two queries PER ROW: a
        // workspace with thousands of tasks would make that thousands of
        // statements per call, and every REST work route would pay it
        // several times while holding dispatch_mutex_.
        // These read the same rows for a whole id list in one statement per
        // chunk, in the same per-owner order the single-row readers use
        // (fetch_links: target_kind, target_id, relation; list_edit_history:
        // edited_at, rowid), so a caller distributing them gets identical
        // vectors. Chunked to stay far below SQLITE_MAX_VARIABLE_NUMBER.
        constexpr std::size_t kBatchIdChunk = 400;

        [[nodiscard]] std::string id_placeholders(std::size_t count)
        {
            std::string out;
            out.reserve(count * 3);
            for (std::size_t i = 0; i < count; ++i)
            {
                out += i == 0 ? "?" : ", ?";
            }
            return out;
        }

        [[nodiscard]] std::expected<std::unordered_map<std::string, std::vector<WorkLink>>, Error> fetch_links_batch(
            Database& db, std::string_view owner_kind, const std::vector<std::string>& owner_ids)
        {
            std::unordered_map<std::string, std::vector<WorkLink>> out;
            for (std::size_t start = 0; start < owner_ids.size(); start += kBatchIdChunk)
            {
                const std::size_t count = std::min(kBatchIdChunk, owner_ids.size() - start);
                auto stmt = Statement::create(
                    db,
                    "SELECT owner_id, target_kind, target_id, relation, " + std::string(kWaitsOnResolvedSql) +
                        " FROM work_link WHERE owner_kind = ? AND owner_id IN (" + id_placeholders(count) +
                        ") ORDER BY owner_id, target_kind, target_id, relation");
                if (!stmt)
                {
                    return std::unexpected(stmt.error());
                }
                if (auto r = stmt->bind(1, owner_kind); !r)
                {
                    return std::unexpected(r.error());
                }
                for (std::size_t i = 0; i < count; ++i)
                {
                    if (auto r = stmt->bind(static_cast<int>(i + 2), owner_ids[start + i]); !r)
                    {
                        return std::unexpected(r.error());
                    }
                }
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
                    out[stmt->column_text(0)].push_back(WorkLink{
                        .target_kind = stmt->column_text(1),
                        .target_id = stmt->column_text(2),
                        .relation = stmt->column_text(3),
                        .target_resolved = stmt->column_is_null(4) ? std::nullopt : std::optional<bool>(stmt->column_int64(4) != 0),
                    });
                }
            }
            return out;
        }

        [[nodiscard]] std::expected<std::unordered_map<std::string, std::vector<EditHistoryEntry>>, Error> list_edit_history_batch(
            Database& db, std::string_view entity_kind, const std::vector<std::string>& entity_ids)
        {
            std::unordered_map<std::string, std::vector<EditHistoryEntry>> out;
            for (std::size_t start = 0; start < entity_ids.size(); start += kBatchIdChunk)
            {
                const std::size_t count = std::min(kBatchIdChunk, entity_ids.size() - start);
                auto stmt = Statement::create(
                    db,
                    "SELECT entity_id, field_name, COALESCE(old_value, ''), edited_by, COALESCE(edited_at, ''), reason, note_kind, note_title "
                    "FROM work_edit_history WHERE entity_kind = ? AND entity_id IN ("
                        + id_placeholders(count) + ") ORDER BY entity_id, edited_at, {SEQ}");
                if (!stmt)
                {
                    return std::unexpected(stmt.error());
                }
                if (auto r = stmt->bind(1, entity_kind); !r)
                {
                    return std::unexpected(r.error());
                }
                for (std::size_t i = 0; i < count; ++i)
                {
                    if (auto r = stmt->bind(static_cast<int>(i + 2), entity_ids[start + i]); !r)
                    {
                        return std::unexpected(r.error());
                    }
                }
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
                    std::string entity_id = stmt->column_text(0);
                    EditHistoryEntry entry{
                        .entity_kind = std::string(entity_kind),
                        .entity_id = entity_id,
                        .field_name = stmt->column_text(1),
                        .old_value = stmt->column_text(2),
                        .edited_by = std::nullopt,
                        .edited_at = stmt->column_text(4),
                        .reason = std::nullopt,
                    };
                    if (!stmt->column_is_null(3))
                    {
                        entry.edited_by = stmt->column_int64(3);
                    }
                    if (!stmt->column_is_null(5))
                    {
                        entry.reason = stmt->column_text(5);
                    }
                    read_note_type(*stmt, 6, entry);
                    out[std::move(entity_id)].push_back(std::move(entry));
                }
            }
            return out;
        }

        // Fills `links` and `edit_history` of every row of a list_plans /
        // list_tasks result with two batched reads instead of two per row.
        template <class Row, class IdOf>
        [[nodiscard]] std::expected<void, Error> attach_links_and_history(
            Database& db, std::string_view kind, std::vector<Row>& rows, IdOf id_of)
        {
            if (rows.empty())
            {
                return {};
            }
            std::vector<std::string> ids;
            ids.reserve(rows.size());
            for (const auto& row : rows)
            {
                ids.push_back(id_of(row));
            }
            auto links = fetch_links_batch(db, kind, ids);
            if (!links)
            {
                return std::unexpected(links.error());
            }
            auto history = list_edit_history_batch(db, kind, ids);
            if (!history)
            {
                return std::unexpected(history.error());
            }
            for (auto& row : rows)
            {
                const std::string& id = id_of(row);
                if (auto found = links->find(id); found != links->end())
                {
                    row.links = std::move(found->second);
                }
                if (auto found = history->find(id); found != history->end())
                {
                    row.edit_history = std::move(found->second);
                }
            }
            return {};
        }
    } // namespace

    std::expected<EditHistoryFieldPage, Error> list_edit_history_field(
        Database& db, std::string_view entity_kind, std::string_view entity_id, std::string_view field_name, std::int64_t limit,
        std::optional<std::string_view> since, std::optional<std::string_view> before, const std::optional<EditHistoryPosition>& after)
    {
        EditHistoryFieldPage page;
        {
            auto count = Statement::create(
                db, "SELECT COUNT(*) FROM work_edit_history WHERE entity_kind = ? AND entity_id = ? AND field_name = ?");
            if (!count)
            {
                return std::unexpected(count.error());
            }
            if (auto r = count->bind(1, entity_kind); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = count->bind(2, entity_id); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = count->bind(3, field_name); !r)
            {
                return std::unexpected(r.error());
            }
            auto row = count->step();
            if (!row)
            {
                return std::unexpected(row.error());
            }
            page.total = *row ? count->column_int64(0) : 0;
        }
        if (limit <= 0)
        {
            return page;
        }
        // `since` goes through SQLite's own datetime() so an ISO form
        // ("2026-09-30T12:00:00Z") compares correctly against the stored
        // "YYYY-MM-DD HH:MM:SS" text.
        std::string sql =
            "SELECT field_name, COALESCE(old_value, ''), edited_by, COALESCE(edited_at, ''), reason, note_kind, note_title, {SEQ} "
            "FROM work_edit_history WHERE entity_kind = ?1 AND entity_id = ?2 AND field_name = ?3";
        if (since)
        {
            sql += " AND edited_at > datetime(?5)";
        }
        if (before)
        {
            // A plain text comparison against the stored "YYYY-MM-DD HH:MM:SS" form (the cursor is
            // normalised below) -- no second SQLite-only datetime() in the portable slice.
            sql += " AND edited_at < ?6";
        }
        if (after)
        {
            // The keyset of the ORDER BY below -- an older second, or the
            // same stored second and a lower sequence. Text against text, like `before`.
            sql += " AND (edited_at < ?7 OR (edited_at = ?7 AND {SEQ} < ?8))";
        }
        sql += " ORDER BY edited_at DESC, {SEQ} DESC LIMIT ?4";
        auto stmt = Statement::create(db, sql);
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = stmt->bind(1, entity_kind); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = stmt->bind(2, entity_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = stmt->bind(3, field_name); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = stmt->bind(4, limit); !r)
        {
            return std::unexpected(r.error());
        }
        if (since)
        {
            if (auto r = stmt->bind(5, *since); !r)
            {
                return std::unexpected(r.error());
            }
        }
        if (before)
        {
            // ISO-8601 ("2026-11-09T12:00:00Z", optional fraction) -> the stored second-resolution text.
            std::string cursor(before->substr(0, 19));
            if (cursor.size() > 10 && cursor[10] == 'T')
            {
                cursor[10] = ' ';
            }
            if (auto r = stmt->bind(6, cursor); !r)
            {
                return std::unexpected(r.error());
            }
        }
        if (after)
        {
            if (auto r = stmt->bind(7, after->edited_at); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = stmt->bind(8, after->seq); !r)
            {
                return std::unexpected(r.error());
            }
        }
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
            EditHistoryEntry entry{
                .entity_kind = std::string(entity_kind),
                .entity_id = std::string(entity_id),
                .field_name = stmt->column_text(0),
                .old_value = stmt->column_text(1),
                .edited_by = std::nullopt,
                .edited_at = stmt->column_text(3),
                .reason = std::nullopt,
            };
            if (!stmt->column_is_null(2))
            {
                entry.edited_by = stmt->column_int64(2);
            }
            if (!stmt->column_is_null(4))
            {
                entry.reason = stmt->column_text(4);
            }
            read_note_type(*stmt, 5, entry);
            entry.seq = stmt->column_int64(7);
            page.entries.push_back(std::move(entry));
        }
        return page;
    }

    std::expected<std::unordered_map<std::string, SessionLinkFlags>, Error> list_session_link_flags(Database& db)
    {
        std::unordered_map<std::string, SessionLinkFlags> flags;
        {
            auto records = Statement::create(db, "SELECT memory_id, COALESCE(title, '') FROM memory WHERE kind = 'session'");
            if (!records)
            {
                return std::unexpected(records.error());
            }
            while (true)
            {
                auto row = records->step();
                if (!row)
                {
                    return std::unexpected(row.error());
                }
                if (!*row)
                {
                    break;
                }
                const std::string id = records->column_text(0);
                const std::string title = records->column_text(1);
                flags[id].named = !title.empty() && title != id && title != "Claude Code session " + id;
            }
        }
        auto agents = Statement::create(db, "SELECT session_id, COALESCE(external_session_id, '') FROM agent_session");
        if (!agents)
        {
            return std::unexpected(agents.error());
        }
        while (true)
        {
            auto row = agents->step();
            if (!row)
            {
                return std::unexpected(row.error());
            }
            if (!*row)
            {
                break;
            }
            flags[agents->column_text(0)].agent = true;
            if (auto external = agents->column_text(1); !external.empty())
            {
                flags[external].agent = true;
            }
        }
        return flags;
    }

    std::expected<CreatePlanResult, Error> create_plan(
        Database& db,
        std::string_view title,
        std::string_view summary,
        std::string_view doc_path,
        std::string_view status,
        const std::vector<TaskDraft>& tasks,
        const std::vector<WorkLink>& links,
        const WorkProvenance& provenance,
        const std::vector<QuestionDraft>& questions,
        std::string_view goal_id,
        int importance,
        std::string_view stage_id)
    {
        if (title.empty())
        {
            return std::unexpected(Error{.code = 0, .message = "a plan needs a title"});
        }
        // Born draft or active only — the other three statuses are ways a
        // plan DIES, and a plan cannot be born dead.
        if (status != "draft" && status != "active")
        {
            return std::unexpected(Error{
                .code = 0, .message = "a plan is created 'draft' or 'active' — got '" + std::string(status) + "'"});
        }
        if (auto r = validate_priority(importance); !r) // same closed 0-3 enum
        {
            return std::unexpected(r.error());
        }

        auto transaction = Transaction::begin(db);
        if (!transaction)
        {
            return std::unexpected(transaction.error());
        }

        if (!goal_id.empty())
        {
            auto goal_exists = row_exists(db, "SELECT 1 FROM goal WHERE goal_id = ?", goal_id);
            if (!goal_exists)
            {
                return std::unexpected(goal_exists.error());
            }
            if (!*goal_exists)
            {
                return std::unexpected(Error{.code = 0, .message = "goal_id: no goal with id `" + std::string(goal_id) + "`"});
            }
            // A frozen release takes no new member.
            if (auto r = check_goal_accepts_member(db, goal_id, ""); !r)
            {
                return std::unexpected(r.error());
            }
        }
        // Born already staged — validated against THIS plan's
        // own goal_id (a plan can't be born staged into a goal it isn't
        // itself a member of; there's no plan-level "override" tier to
        // fall back to the way a task can fall back to its plan's).
        if (!stage_id.empty())
        {
            if (auto r = validate_stage_in_goal(db, stage_id, goal_id); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = check_stage_accepts_binding(db, stage_id); !r)
            {
                return std::unexpected(r.error());
            }
        }

        auto plan_id = generate_work_id(db);
        if (!plan_id)
        {
            return std::unexpected(plan_id.error());
        }

        auto insert = Statement::create(
            db,
            "INSERT INTO plan (plan_id, workspace_id, repo_id, title, summary, status, superseded_by, doc_path, "
            "author_id, created_at, updated_at, goal_id, importance, stage_id) "
            "VALUES (?, ?, ?, ?, ?, ?, NULL, ?, ?, {NOW}, {NOW}, ?, ?, ?)");
        if (!insert)
        {
            return std::unexpected(insert.error());
        }
        if (auto r = insert->bind(1, *plan_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = insert->bind(2, provenance.workspace_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = bind_int_or_null(*insert, 3, provenance.repo_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = insert->bind(4, title); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = bind_text_or_null(*insert, 5, summary); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = insert->bind(6, status); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = bind_text_or_null(*insert, 7, doc_path); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = bind_int_or_null(*insert, 8, provenance.author_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (goal_id.empty())
        {
            if (auto r = insert->bind_null(9); !r)
            {
                return std::unexpected(r.error());
            }
        }
        else if (auto r = insert->bind(9, goal_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = insert->bind(10, static_cast<std::int64_t>(importance)); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = bind_text_or_null(*insert, 11, stage_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = insert->step(); !r)
        {
            return std::unexpected(r.error());
        }

        if (auto r = insert_work_fts(db, "plan", *plan_id, title, summary); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = insert_work_links(db, "plan", *plan_id, links); !r)
        {
            return std::unexpected(r.error());
        }

        CreatePlanResult result{.plan_id = *plan_id, .task_ids = {}, .question_ids = {}};
        result.task_ids.reserve(tasks.size());
        for (std::size_t i = 0; i < tasks.size(); ++i)
        {
            auto task_id = insert_task(db, *plan_id, tasks[i], static_cast<std::int64_t>(i), provenance);
            if (!task_id)
            {
                return std::unexpected(task_id.error());
            }
            result.task_ids.push_back(*task_id);
        }
        // Born with its open questions — the tasks-batch principle
        // applied to rulings.
        result.question_ids.reserve(questions.size());
        for (std::size_t i = 0; i < questions.size(); ++i)
        {
            auto question_id = insert_question(db, *plan_id, questions[i], static_cast<std::int64_t>(i), provenance);
            if (!question_id)
            {
                return std::unexpected(question_id.error());
            }
            result.question_ids.push_back(*question_id);
        }

        if (auto r = transaction->commit(); !r)
        {
            return std::unexpected(r.error());
        }
        return result;
    }

    std::expected<std::vector<std::string>, Error> create_questions(
        Database& db,
        std::optional<std::string_view> plan_id,
        const std::vector<QuestionDraft>& questions,
        const WorkProvenance& provenance)
    {
        if (questions.empty())
        {
            return std::unexpected(Error{.code = 0, .message = "create_questions: no questions given"});
        }
        auto transaction = Transaction::begin(db);
        if (!transaction)
        {
            return std::unexpected(transaction.error());
        }

        WorkProvenance effective = provenance;
        std::optional<std::int64_t> next_ordinal;
        if (plan_id)
        {
            // Same container rules as add_tasks: the plan decides the
            // workspace, ordinals continue after its questions' maximum.
            auto plan_workspace = Statement::create(db, "SELECT workspace_id FROM plan WHERE plan_id = ?");
            if (!plan_workspace)
            {
                return std::unexpected(plan_workspace.error());
            }
            if (auto r = plan_workspace->bind(1, *plan_id); !r)
            {
                return std::unexpected(r.error());
            }
            auto plan_row = plan_workspace->step();
            if (!plan_row)
            {
                return std::unexpected(plan_row.error());
            }
            if (!*plan_row)
            {
                return std::unexpected(Error{.code = 0, .message = "create_questions: no plan with id `" + std::string(*plan_id) + "`"});
            }
            effective.workspace_id = plan_workspace->column_int64(0);

            auto max_stmt = Statement::create(db, "SELECT COALESCE(MAX(ordinal) + 1, 0) FROM question WHERE plan_id = ?");
            if (!max_stmt)
            {
                return std::unexpected(max_stmt.error());
            }
            if (auto r = max_stmt->bind(1, *plan_id); !r)
            {
                return std::unexpected(r.error());
            }
            auto row = max_stmt->step();
            if (!row)
            {
                return std::unexpected(row.error());
            }
            next_ordinal = max_stmt->column_int64(0);
        }

        std::vector<std::string> ids;
        ids.reserve(questions.size());
        for (const auto& draft : questions)
        {
            auto question_id = insert_question(db, plan_id, draft, next_ordinal, effective);
            if (!question_id)
            {
                return std::unexpected(question_id.error());
            }
            ids.push_back(*question_id);
            if (next_ordinal)
            {
                ++*next_ordinal;
            }
        }
        if (plan_id)
        {
            if (auto r = touch_plan_updated_at(db, *plan_id); !r)
            {
                return std::unexpected(r.error());
            }
        }
        if (auto r = transaction->commit(); !r)
        {
            return std::unexpected(r.error());
        }
        return ids;
    }

    std::expected<void, Error> answer_question(
        Database& db,
        std::string_view question_id,
        std::string_view answer,
        std::optional<std::int64_t> chosen_option,
        std::optional<std::int64_t> answered_by,
        std::optional<std::string_view> accepted_proposal_id,
        const std::vector<ChannelAttachmentInput>& attachments,
        const std::vector<int>& remove_attachments)
    {
        if (answer.empty() && !chosen_option)
        {
            return std::unexpected(Error{
                .code = 0, .message = "a ruling needs substance: answer text, a chosen option, or both"});
        }
        if (chosen_option && *chosen_option < 0)
        {
            return std::unexpected(Error{.code = 0, .message = "chosen_option cannot be negative"});
        }
        // The ruling and its images are one
        // write. Join the caller's transaction when one is open (Transaction
        // does not nest), else open one -- ChannelStore's append_channel_post
        // idiom. Every early return below rolls the whole ruling back.
        std::optional<Transaction> own_transaction;
        if (!db.in_transaction())
        {
            auto begun = Transaction::begin(db);
            if (!begun)
            {
                return std::unexpected(begun.error());
            }
            own_transaction.emplace(std::move(*begun));
        }
        auto exists = row_exists(db, "SELECT 1 FROM question WHERE question_id = ?", question_id);
        if (!exists)
        {
            return std::unexpected(exists.error());
        }
        if (!*exists)
        {
            return std::unexpected(Error{.code = 0, .message = "answer_question: no question with id `" + std::string(question_id) + "`"});
        }
        // A real FK-shaped check (unlike chosen_option's opaque
        // JSON bounds, which stay the tool's job) — the named proposal
        // must exist AND belong to THIS question, not just exist somewhere.
        if (accepted_proposal_id && !accepted_proposal_id->empty())
        {
            auto owns_stmt =
                Statement::create(db, "SELECT 1 FROM question_proposal WHERE proposal_id = ? AND question_id = ?");
            if (!owns_stmt)
            {
                return std::unexpected(owns_stmt.error());
            }
            if (auto r = owns_stmt->bind(1, *accepted_proposal_id); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = owns_stmt->bind(2, question_id); !r)
            {
                return std::unexpected(r.error());
            }
            auto owns_row = owns_stmt->step();
            if (!owns_row)
            {
                return std::unexpected(owns_row.error());
            }
            if (!*owns_row)
            {
                return std::unexpected(Error{
                    .code = 0,
                    .message = "answer_question: no proposal `" + std::string(*accepted_proposal_id) + "` on question `" +
                        std::string(question_id) + "`"});
            }
        }

        auto stmt = Statement::create(
            db,
            "UPDATE question SET status = 'answered', answer = ?, chosen_option = ?, answered_by = ?, "
            "accepted_proposal_id = ?, answered_at = {NOW}, updated_at = {NOW} WHERE question_id = ?");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = bind_text_or_null(*stmt, 1, answer); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = bind_int_or_null(*stmt, 2, chosen_option); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = bind_int_or_null(*stmt, 3, answered_by); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = bind_text_or_null(*stmt, 4, accepted_proposal_id.value_or(std::string_view{})); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = stmt->bind(5, question_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = stmt->step(); !r)
        {
            return std::unexpected(r.error());
        }
        // A re-answer keeps the ruling's images: only the listed n go (first, so
        // an n always means a file the caller saw), then the new files are
        // appended. A listed n that is not there refuses the whole ruling.
        if (!remove_attachments.empty())
        {
            std::vector<int> wanted = remove_attachments;
            std::sort(wanted.begin(), wanted.end());
            wanted.erase(std::unique(wanted.begin(), wanted.end()), wanted.end());
            auto removed = remove_question_attachments(db, question_id, QuestionAttachmentSlot::Ruling, "", wanted);
            if (!removed)
            {
                return std::unexpected(removed.error());
            }
            if (static_cast<std::size_t>(*removed) != wanted.size())
            {
                return std::unexpected(Error{
                    .code = 0,
                    .message = "answer_question: remove_attachments names an image that is not on the ruling of question `" +
                        std::string(question_id) + "` (" + std::to_string(*removed) + " of " + std::to_string(wanted.size()) +
                        " found); nothing was changed"});
            }
        }
        if (auto r = insert_question_attachments(db, question_id, QuestionAttachmentSlot::Ruling, "", attachments, answered_by); !r)
        {
            return std::unexpected(r.error());
        }
        if (own_transaction)
        {
            if (auto r = own_transaction->commit(); !r)
            {
                return std::unexpected(r.error());
            }
        }
        return {};
    }

    std::expected<void, Error> withdraw_question(
        Database& db, std::string_view question_id, std::string_view note, std::optional<std::int64_t> withdrawn_by)
    {
        if (note.empty())
        {
            return std::unexpected(Error{
                .code = 0, .message = "withdrawing a question needs a note saying why — questions die for reasons worth recording"});
        }
        auto exists = row_exists(db, "SELECT 1 FROM question WHERE question_id = ?", question_id);
        if (!exists)
        {
            return std::unexpected(exists.error());
        }
        if (!*exists)
        {
            return std::unexpected(Error{.code = 0, .message = "withdraw_question: no question with id `" + std::string(question_id) + "`"});
        }
        auto stmt = Statement::create(
            db,
            "UPDATE question SET status = 'withdrawn', answer = ?, chosen_option = NULL, accepted_proposal_id = NULL, "
            "answered_by = ?, answered_at = {NOW}, updated_at = {NOW} WHERE question_id = ?");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = stmt->bind(1, note); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = bind_int_or_null(*stmt, 2, withdrawn_by); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = stmt->bind(3, question_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = stmt->step(); !r)
        {
            return std::unexpected(r.error());
        }
        return {};
    }

    std::expected<void, Error> update_question_tier(
        Database& db, std::string_view question_id, int tier, std::string_view ruled_by_node, std::optional<std::int64_t> edited_by)
    {
        if (tier < 1 || tier > 3)
        {
            return std::unexpected(Error{.code = 0, .message = "update_question_tier: tier is 1, 2 or 3"});
        }
        auto transaction = Transaction::begin(db);
        if (!transaction)
        {
            return std::unexpected(transaction.error());
        }
        auto status = read_current_value(db, "SELECT status FROM question WHERE question_id = ?", question_id);
        if (!status)
        {
            return std::unexpected(status.error());
        }
        if (status->empty())
        {
            return std::unexpected(
                Error{.code = 0, .message = "update_question_tier: no question with id `" + std::string(question_id) + "`"});
        }
        if (*status != "open")
        {
            return std::unexpected(Error{.code = 0, .message = "update_question_tier: the question is " + *status + "; only an open question can be re-tiered"});
        }
        auto old_tier = read_current_value(db, "SELECT CAST(tier AS TEXT) FROM question WHERE question_id = ?", question_id);
        if (!old_tier)
        {
            return std::unexpected(old_tier.error());
        }
        auto old_node = read_current_value(db, "SELECT COALESCE(ruled_by_node, '') FROM question WHERE question_id = ?", question_id);
        if (!old_node)
        {
            return std::unexpected(old_node.error());
        }
        if (auto r = record_edit_history(db, "question", question_id, "tier", *old_tier, edited_by); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = record_edit_history(db, "question", question_id, "ruled_by_node", *old_node, edited_by); !r)
        {
            return std::unexpected(r.error());
        }
        auto stmt = Statement::create(
            db, "UPDATE question SET tier = ?, tier_source = 'human', ruled_by_node = ?, updated_at = {NOW} WHERE question_id = ?");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = stmt->bind(1, static_cast<std::int64_t>(tier)); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = bind_text_or_null(*stmt, 2, ruled_by_node); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = stmt->bind(3, question_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = stmt->step(); !r)
        {
            return std::unexpected(r.error());
        }
        return transaction->commit();
    }

    std::expected<void, Error> update_question_content(
        Database& db, std::string_view question_id, const QuestionContentUpdate& update)
    {
        if (!update.title && !update.body && !update.plan_id)
        {
            return std::unexpected(Error{.code = 0, .message = "update_question_content: nothing to update"});
        }
        if (update.title && update.title->empty())
        {
            return std::unexpected(
                Error{.code = 0, .message = "update_question_content: title cannot be cleared to empty — a question always needs one"});
        }

        auto transaction = Transaction::begin(db);
        if (!transaction)
        {
            return std::unexpected(transaction.error());
        }

        auto exists = row_exists(db, "SELECT 1 FROM question WHERE question_id = ?", question_id);
        if (!exists)
        {
            return std::unexpected(exists.error());
        }
        if (!*exists)
        {
            return std::unexpected(
                Error{.code = 0, .message = "update_question_content: no question with id `" + std::string(question_id) + "`"});
        }

        if (update.title)
        {
            auto old_title = read_current_value(db, "SELECT title FROM question WHERE question_id = ?", question_id);
            if (!old_title)
            {
                return std::unexpected(old_title.error());
            }
            if (auto r = record_edit_history(db, "question", question_id, "title", *old_title, update.edited_by); !r)
            {
                return std::unexpected(r.error());
            }
        }
        if (update.body)
        {
            auto old_body = read_current_value(db, "SELECT COALESCE(body, '') FROM question WHERE question_id = ?", question_id);
            if (!old_body)
            {
                return std::unexpected(old_body.error());
            }
            if (auto r = record_edit_history(db, "question", question_id, "body", *old_body, update.edited_by); !r)
            {
                return std::unexpected(r.error());
            }
        }

        // move the question onto another plan (or loose). Only the container
        // changes -- status, answer, options, proposals, tier, ruled_by_node and the decision memory stay.
        if (update.plan_id)
        {
            if (auto r = move_question_to_plan(db, question_id, *update.plan_id, update.edited_by); !r)
            {
                return std::unexpected(r.error());
            }
        }
        if (!update.title && !update.body)
        {
            if (auto r = transaction->commit(); !r)
            {
                return std::unexpected(r.error());
            }
            return {};
        }

        std::string sql = "UPDATE question SET updated_at = {NOW}";
        if (update.title)
        {
            sql += ", title = ?";
        }
        if (update.body)
        {
            sql += ", body = ?";
        }
        sql += " WHERE question_id = ?";

        auto stmt = Statement::create(db, sql);
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        int bind_index = 1;
        if (update.title)
        {
            if (auto r = stmt->bind(bind_index++, *update.title); !r)
            {
                return std::unexpected(r.error());
            }
        }
        if (update.body)
        {
            if (auto r = stmt->bind(bind_index++, *update.body); !r)
            {
                return std::unexpected(r.error());
            }
        }
        if (auto r = stmt->bind(bind_index, question_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = stmt->step(); !r)
        {
            return std::unexpected(r.error());
        }

        // Keep work_fts in sync — questions carry the same
        // (title, body) shape into it as plans/tasks.
        auto current = Statement::create(db, "SELECT title, COALESCE(body, '') FROM question WHERE question_id = ?");
        if (!current)
        {
            return std::unexpected(current.error());
        }
        if (auto r = current->bind(1, question_id); !r)
        {
            return std::unexpected(r.error());
        }
        auto row = current->step();
        if (!row)
        {
            return std::unexpected(row.error());
        }
        if (*row)
        {
            if (auto r = update_work_fts(db, "question", question_id, current->column_text(0), current->column_text(1)); !r)
            {
                return std::unexpected(r.error());
            }
        }

        if (auto r = transaction->commit(); !r)
        {
            return std::unexpected(r.error());
        }
        return {};
    }

    std::expected<std::string, Error> propose_answer(
        Database& db, std::string_view question_id, std::string_view body, std::optional<std::int64_t> author_id,
        const std::vector<ChannelAttachmentInput>& attachments)
    {
        if (body.empty())
        {
            return std::unexpected(Error{.code = 0, .message = "a proposal needs body text"});
        }
        // The proposal and its images are
        // one write -- joined or opened exactly as answer_question does.
        std::optional<Transaction> own_transaction;
        if (!db.in_transaction())
        {
            auto begun = Transaction::begin(db);
            if (!begun)
            {
                return std::unexpected(begun.error());
            }
            own_transaction.emplace(std::move(*begun));
        }
        // One query gets both existence and the status/workspace this
        // proposal inherits — the same shape answer_question/
        // withdraw_question would need if they also had to carry a
        // workspace_id forward.
        auto lookup = Statement::create(db, "SELECT status, workspace_id FROM question WHERE question_id = ?");
        if (!lookup)
        {
            return std::unexpected(lookup.error());
        }
        if (auto r = lookup->bind(1, question_id); !r)
        {
            return std::unexpected(r.error());
        }
        auto row = lookup->step();
        if (!row)
        {
            return std::unexpected(row.error());
        }
        if (!*row)
        {
            return std::unexpected(Error{.code = 0, .message = "propose_answer: no question with id `" + std::string(question_id) + "`"});
        }
        const auto status = lookup->column_text(0);
        const auto workspace_id = lookup->column_int64(1);
        if (status != "open")
        {
            // The standing can't-act-on-a-closed-thing rule (create_plan
            // refusing a born-done row is the same discipline one tier up).
            return std::unexpected(Error{
                .code = 0,
                .message = "propose_answer: question `" + std::string(question_id) + "` is already " + status +
                    " — proposals are only accepted on open questions"});
        }

        auto proposal_id = generate_work_id(db);
        if (!proposal_id)
        {
            return std::unexpected(proposal_id.error());
        }
        auto insert = Statement::create(
            db,
            "INSERT INTO question_proposal (proposal_id, question_id, workspace_id, body, author_id, created_at) "
            "VALUES (?, ?, ?, ?, ?, {NOW})");
        if (!insert)
        {
            return std::unexpected(insert.error());
        }
        if (auto r = insert->bind(1, *proposal_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = insert->bind(2, question_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = insert->bind(3, workspace_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = insert->bind(4, body); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = bind_int_or_null(*insert, 5, author_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = insert->step(); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = insert_question_attachments(db, question_id, QuestionAttachmentSlot::Proposal, *proposal_id, attachments, author_id);
            !r)
        {
            return std::unexpected(r.error());
        }
        if (own_transaction)
        {
            if (auto r = own_transaction->commit(); !r)
            {
                return std::unexpected(r.error());
            }
        }
        return *proposal_id;
    }

    namespace
    {
        // A proposal-slot record goes to the
        // proposal it names; a record naming none of `proposals` is dropped.
        void place_proposal_attachment(std::span<ProposalRow> proposals, QuestionAttachmentRecord&& record)
        {
            for (auto& proposal : proposals)
            {
                if (proposal.proposal_id == record.proposal_id)
                {
                    proposal.attachments.push_back(std::move(record));
                    return;
                }
            }
        }

        // Hands one question's attachment rows to where a reader looks for
        // them: slot 'question' -> attachments, 'ruling' -> answer_attachments,
        // 'proposal' -> that proposal's attachments (so `question.proposals`
        // must already be loaded). Each group arrives in n order and keeps it.
        void place_question_attachments(QuestionRow& question, std::vector<QuestionAttachmentRecord>&& records)
        {
            for (auto& record : records)
            {
                switch (record.slot)
                {
                case QuestionAttachmentSlot::Question:
                    question.attachments.push_back(std::move(record));
                    break;
                case QuestionAttachmentSlot::Ruling:
                    question.answer_attachments.push_back(std::move(record));
                    break;
                case QuestionAttachmentSlot::Proposal:
                    place_proposal_attachment(question.proposals, std::move(record));
                    break;
                }
            }
        }

        // Every image of a whole listing from ONE query (per
        // kQuestionAttachmentIdsPerQuery questions) -- never one per question:
        // a board of several hundred questions must not pay a query per row.
        [[nodiscard]] std::expected<void, Error> fill_question_attachments(Database& db, std::vector<QuestionRow>& questions)
        {
            if (questions.empty())
            {
                return {};
            }
            std::vector<std::string> ids;
            ids.reserve(questions.size());
            for (const auto& question : questions)
            {
                ids.push_back(question.question_id);
            }
            auto found = list_question_attachments_for(db, ids);
            if (!found)
            {
                return std::unexpected(found.error());
            }
            if (found->empty())
            {
                return {};
            }
            for (auto& question : questions)
            {
                if (auto records = found->find(question.question_id); records != found->end())
                {
                    place_question_attachments(question, std::move(records->second));
                    found->erase(records);
                }
            }
            return {};
        }

        // The proposal rows alone, oldest first. The question listings take
        // them from here and fill the images of the whole listing in one go
        // (fill_question_attachments); the public list_proposals adds the
        // images of its one question itself.
        [[nodiscard]] std::expected<std::vector<ProposalRow>, Error> select_proposals(Database& db, std::string_view question_id)
        {
            auto stmt = Statement::create(
                // rowid, not proposal_id, breaks a created_at tie: created_at
                // is second-granularity (datetime('now')), so two proposals
                // posted within the same second — routine in a fast-moving
                // discussion, or just two calls in one test — would otherwise
                // sort by their random hex id, silently reordering "who
                // proposed first." rowid is monotonic insertion order for a
                // normal (non-WITHOUT ROWID) table, which proposal_id being
                // TEXT doesn't disqualify.
                db, std::string(kProposalSelect) + "WHERE question_id = ? ORDER BY created_at, {SEQ}");
            if (!stmt)
            {
                return std::unexpected(stmt.error());
            }
            if (auto r = stmt->bind(1, question_id); !r)
            {
                return std::unexpected(r.error());
            }
            std::vector<ProposalRow> out;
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
                auto proposal = read_proposal_row(*stmt);
                if (!proposal)
                {
                    return std::unexpected(proposal.error());
                }
                out.push_back(std::move(*proposal));
            }
            return out;
        }
    } // namespace

    std::expected<std::vector<ProposalRow>, Error> list_proposals(Database& db, std::string_view question_id)
    {
        auto proposals = select_proposals(db, question_id);
        if (!proposals || proposals->empty())
        {
            return proposals;
        }
        auto records = list_question_attachments(db, question_id);
        if (!records)
        {
            return std::unexpected(records.error());
        }
        for (auto& record : *records)
        {
            if (record.slot == QuestionAttachmentSlot::Proposal)
            {
                place_proposal_attachment(*proposals, std::move(record));
            }
        }
        return proposals;
    }

    std::expected<std::optional<ProposalRow>, Error> get_proposal(Database& db, std::string_view proposal_id)
    {
        auto stmt = Statement::create(db, std::string(kProposalSelect) + "WHERE proposal_id = ?");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = stmt->bind(1, proposal_id); !r)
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
            return std::optional<ProposalRow>{std::nullopt};
        }
        auto proposal = read_proposal_row(*stmt);
        if (!proposal)
        {
            return std::unexpected(proposal.error());
        }
        auto records = list_question_attachments(db, proposal->question_id);
        if (!records)
        {
            return std::unexpected(records.error());
        }
        for (auto& record : *records)
        {
            if (record.slot == QuestionAttachmentSlot::Proposal)
            {
                place_proposal_attachment(std::span<ProposalRow>(&*proposal, 1), std::move(record));
            }
        }
        return std::optional<ProposalRow>{std::move(*proposal)};
    }

    std::expected<std::vector<QuestionRow>, Error> list_questions(
        Database& db, std::int64_t workspace_id, const QuestionFilter& filter)
    {
        std::string sql = std::string(kQuestionSelect) + "WHERE workspace_id = ?1";
        if (filter.plan_id)
        {
            sql += " AND plan_id = ?2";
        }
        if (filter.status)
        {
            sql += " AND status = ?3";
        }
        sql += " ORDER BY ordinal, created_at, question_id";
        auto stmt = Statement::create(db, sql);
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = stmt->bind(1, workspace_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (filter.plan_id)
        {
            if (auto r = stmt->bind(2, *filter.plan_id); !r)
            {
                return std::unexpected(r.error());
            }
        }
        if (filter.status)
        {
            if (auto r = stmt->bind(3, *filter.status); !r)
            {
                return std::unexpected(r.error());
            }
        }
        std::vector<QuestionRow> out;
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
            auto question = read_question_row(*stmt);
            if (!question)
            {
                return std::unexpected(question.error());
            }
            out.push_back(std::move(*question));
        }
        for (auto& question : out)
        {
            auto links = fetch_links(db, "question", question.question_id);
            if (!links)
            {
                return std::unexpected(links.error());
            }
            question.links = std::move(*links);
            auto proposals = select_proposals(db, question.question_id);
            if (!proposals)
            {
                return std::unexpected(proposals.error());
            }
            question.proposals = std::move(*proposals);
            auto edit_history = list_edit_history(db, "question", question.question_id);
            if (!edit_history)
            {
                return std::unexpected(edit_history.error());
            }
            question.edit_history = std::move(*edit_history);
        }
        // One attachment query for the whole listing.
        if (auto r = fill_question_attachments(db, out); !r)
        {
            return std::unexpected(r.error());
        }
        return out;
    }

    std::expected<std::vector<QuestionRow>, Error> list_questions_for_workspaces(
        Database& db, const std::optional<std::vector<std::int64_t>>& workspace_ids, const QuestionFilter& filter)
    {
        // A principal with zero memberships is a real, valid caller (not
        // an error) — "IN ()" is invalid SQLite syntax, so this is the one
        // case worth short-circuiting before ever building a statement.
        if (workspace_ids && workspace_ids->empty())
        {
            return std::vector<QuestionRow>{};
        }

        std::string sql = std::string(kQuestionSelect) + "WHERE 1 = 1";
        if (workspace_ids)
        {
            sql += " AND workspace_id IN (";
            for (std::size_t i = 0; i < workspace_ids->size(); ++i)
            {
                sql += (i == 0) ? "?" : ", ?";
            }
            sql += ")";
        }
        if (filter.plan_id)
        {
            sql += " AND plan_id = ?";
        }
        if (filter.status)
        {
            sql += " AND status = ?";
        }
        sql += " ORDER BY ordinal, created_at, question_id";

        auto stmt = Statement::create(db, sql);
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        int index = 1;
        if (workspace_ids)
        {
            for (const auto workspace_id : *workspace_ids)
            {
                if (auto r = stmt->bind(index++, workspace_id); !r)
                {
                    return std::unexpected(r.error());
                }
            }
        }
        if (filter.plan_id)
        {
            if (auto r = stmt->bind(index++, *filter.plan_id); !r)
            {
                return std::unexpected(r.error());
            }
        }
        if (filter.status)
        {
            if (auto r = stmt->bind(index++, *filter.status); !r)
            {
                return std::unexpected(r.error());
            }
        }
        std::vector<QuestionRow> out;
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
            auto question = read_question_row(*stmt);
            if (!question)
            {
                return std::unexpected(question.error());
            }
            out.push_back(std::move(*question));
        }
        for (auto& question : out)
        {
            auto links = fetch_links(db, "question", question.question_id);
            if (!links)
            {
                return std::unexpected(links.error());
            }
            question.links = std::move(*links);
            auto proposals = select_proposals(db, question.question_id);
            if (!proposals)
            {
                return std::unexpected(proposals.error());
            }
            question.proposals = std::move(*proposals);
            auto edit_history = list_edit_history(db, "question", question.question_id);
            if (!edit_history)
            {
                return std::unexpected(edit_history.error());
            }
            question.edit_history = std::move(*edit_history);
        }
        // One attachment query for the whole listing.
        if (auto r = fill_question_attachments(db, out); !r)
        {
            return std::unexpected(r.error());
        }
        return out;
    }

    std::expected<std::optional<QuestionRow>, Error> get_question(Database& db, std::string_view question_id)
    {
        auto stmt = Statement::create(db, std::string(kQuestionSelect) + "WHERE question_id = ?");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = stmt->bind(1, question_id); !r)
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
            return std::optional<QuestionRow>{};
        }
        auto question = read_question_row(*stmt);
        if (!question)
        {
            return std::unexpected(question.error());
        }
        auto links = fetch_links(db, "question", question->question_id);
        if (!links)
        {
            return std::unexpected(links.error());
        }
        question->links = std::move(*links);
        auto proposals = select_proposals(db, question->question_id);
        if (!proposals)
        {
            return std::unexpected(proposals.error());
        }
        question->proposals = std::move(*proposals);
        auto edit_history = list_edit_history(db, "question", question->question_id);
        if (!edit_history)
        {
            return std::unexpected(edit_history.error());
        }
        question->edit_history = std::move(*edit_history);
        // The question's, the ruling's and every proposal's
        // images from one query.
        auto attachments = list_question_attachments(db, question->question_id);
        if (!attachments)
        {
            return std::unexpected(attachments.error());
        }
        place_question_attachments(*question, std::move(*attachments));
        return std::optional<QuestionRow>{std::move(*question)};
    }

    std::expected<std::string, Error> create_goal(
        Database& db,
        std::string_view title,
        std::string_view summary,
        std::string_view status,
        std::optional<std::int64_t> ordinal,
        const WorkProvenance& provenance,
        std::string_view tag)
    {
        if (title.empty())
        {
            return std::unexpected(Error{.code = 0, .message = "a goal needs a title"});
        }
        if (status != "planned" && status != "current")
        {
            return std::unexpected(Error{
                .code = 0, .message = "a goal is created 'planned' or 'current' — got '" + std::string(status) + "'"});
        }
        auto transaction = Transaction::begin(db);
        if (!transaction)
        {
            return std::unexpected(transaction.error());
        }
        auto goal_id = generate_work_id(db);
        if (!goal_id)
        {
            return std::unexpected(goal_id.error());
        }
        auto insert = Statement::create(
            db,
            "INSERT INTO goal (goal_id, workspace_id, title, summary, status, ordinal, author_id, tag, created_at, updated_at) "
            "VALUES (?, ?, ?, ?, ?, ?, ?, ?, {NOW}, {NOW})");
        if (!insert)
        {
            return std::unexpected(insert.error());
        }
        if (auto r = insert->bind(1, *goal_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = insert->bind(2, provenance.workspace_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = insert->bind(3, title); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = bind_text_or_null(*insert, 4, summary); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = insert->bind(5, status); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = bind_int_or_null(*insert, 6, ordinal); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = bind_int_or_null(*insert, 7, provenance.author_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = bind_text_or_null(*insert, 8, tag); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = insert->step(); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = insert_work_fts(db, "goal", *goal_id, title, summary); !r)
        {
            return std::unexpected(r.error());
        }
        // A release is born with its computed gates.
        if (auto r = ensure_computed_gate_rows(db, *goal_id, ""); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = transaction->commit(); !r)
        {
            return std::unexpected(r.error());
        }
        return *goal_id;
    }

    std::expected<std::string, Error> create_goal_stage(
        Database& db,
        std::string_view goal_id,
        std::string_view title,
        std::optional<std::int64_t> ordinal,
        std::string_view status,
        const WorkProvenance& provenance)
    {
        if (title.empty())
        {
            return std::unexpected(Error{.code = 0, .message = "a stage needs a title"});
        }
        if (status != "planned" && status != "open" && status != "current")
        {
            return std::unexpected(Error{
                .code = 0, .message = "a stage is created 'planned' or 'open' — got '" + std::string(status) + "'"});
        }
        // goal_stage's lifecycle is planned|
        // open|passed. 'current' (the pre-v101 word the `work stage` tool
        // and its callers still pass) is stored as 'open', so the CHECK
        // never sees it.
        if (status == "current")
        {
            status = "open";
        }
        auto transaction = Transaction::begin(db);
        if (!transaction)
        {
            return std::unexpected(transaction.error());
        }
        auto goal_exists = row_exists(db, "SELECT 1 FROM goal WHERE goal_id = ?", goal_id);
        if (!goal_exists)
        {
            return std::unexpected(goal_exists.error());
        }
        if (!*goal_exists)
        {
            return std::unexpected(Error{.code = 0, .message = "goal_id: no goal with id `" + std::string(goal_id) + "`"});
        }
        // Born open = planned + the planned→open
        // transition, so it must clear the same checks.
        const bool born_open = status == "open";
        if (born_open)
        {
            if (auto r = check_stage_can_open(db, goal_id, "", ordinal); !r)
            {
                return std::unexpected(r.error());
            }
        }
        auto stage_id = generate_work_id(db);
        if (!stage_id)
        {
            return std::unexpected(stage_id.error());
        }
        auto insert = Statement::create(
            db,
            std::string("INSERT INTO goal_stage (stage_id, goal_id, title, ordinal, status, author_id, created_at, updated_at, opened_at) "
                        "VALUES (?, ?, ?, ?, ?, ?, {NOW}, {NOW}, ") +
                (born_open ? "{NOW})" : "NULL)"));
        if (!insert)
        {
            return std::unexpected(insert.error());
        }
        if (auto r = insert->bind(1, *stage_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = insert->bind(2, goal_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = insert->bind(3, title); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = bind_int_or_null(*insert, 4, ordinal); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = insert->bind(5, status); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = bind_int_or_null(*insert, 6, provenance.author_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = insert->step(); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = ensure_computed_gate_rows(db, goal_id, *stage_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = transaction->commit(); !r)
        {
            return std::unexpected(r.error());
        }
        return *stage_id;
    }

    std::expected<WorkMembership, Error> compute_work_membership(Database& db, std::int64_t workspace_id)
    {
        auto scan = compute_goal_contributions(db, workspace_id);
        if (!scan)
        {
            return std::unexpected(scan.error());
        }
        return membership_of(*scan);
    }

    std::expected<WorkScopeMembers, Error> goal_members(Database& db, std::string_view goal_id)
    {
        auto workspace_id = goal_workspace_id(db, goal_id);
        if (!workspace_id)
        {
            return std::unexpected(workspace_id.error());
        }
        auto scan = compute_goal_contributions(db, *workspace_id);
        if (!scan)
        {
            return std::unexpected(scan.error());
        }
        auto found = scan->goals.find(std::string(goal_id));
        return found != scan->goals.end() ? members_of(found->second) : WorkScopeMembers{};
    }

    std::expected<WorkScopeMembers, Error> stage_members(Database& db, std::string_view stage_id)
    {
        auto goal_id = read_current_value(db, "SELECT goal_id FROM goal_stage WHERE stage_id = ?", stage_id);
        if (!goal_id)
        {
            return std::unexpected(goal_id.error());
        }
        if (goal_id->empty())
        {
            return std::unexpected(Error{.code = 0, .message = "stage_id: no stage with id `" + std::string(stage_id) + "`"});
        }
        auto workspace_id = goal_workspace_id(db, *goal_id);
        if (!workspace_id)
        {
            return std::unexpected(workspace_id.error());
        }
        auto scan = compute_goal_contributions(db, *workspace_id);
        if (!scan)
        {
            return std::unexpected(scan.error());
        }
        return members_or_empty(scan->stages, std::string(stage_id));
    }

    std::string goal_reached_decision_body(const GoalOverview& goal)
    {
        std::string body = goal.summary;
        body += (body.empty() ? "" : "\n") + std::string("reached with ") + std::to_string(goal.plan_done) + "/" +
            std::to_string(goal.plan_total) + " member plan(s) done";
        if (!goal.tag.empty())
        {
            body += "\ntag: " + goal.tag;
        }
        if (!goal.released_sha.empty())
        {
            body += "\nreleased at: " + goal.released_sha;
        }
        if (!goal.release_note.empty())
        {
            body += "\n\n## Release note\n\n" + goal.release_note;
        }
        return body;
    }

    std::expected<std::vector<GoalStageRow>, Error> list_goal_stages(Database& db, std::string_view goal_id)
    {
        auto exists = row_exists(db, "SELECT 1 FROM goal WHERE goal_id = ?", goal_id);
        if (!exists)
        {
            return std::unexpected(exists.error());
        }
        if (!*exists)
        {
            return std::vector<GoalStageRow>{};
        }
        auto workspace_id = goal_workspace_id(db, goal_id);
        if (!workspace_id)
        {
            return std::unexpected(workspace_id.error());
        }
        auto membership = compute_work_membership(db, *workspace_id);
        if (!membership)
        {
            return std::unexpected(membership.error());
        }
        return evaluated_goal_stages(db, goal_id, *membership);
    }

    std::expected<std::optional<GoalStageRow>, Error> get_goal_stage(Database& db, std::string_view stage_id)
    {
        auto stage = read_goal_stage(db, stage_id);
        if (!stage || !*stage)
        {
            return stage;
        }
        auto members = stage_members(db, stage_id);
        if (!members)
        {
            return std::unexpected(members.error());
        }
        if (auto r = evaluate_stage(db, **stage, *members); !r)
        {
            return std::unexpected(r.error());
        }
        return stage;
    }

    std::expected<bool, Error> update_goal_stage(Database& db, std::string_view stage_id, const GoalStageUpdate& update)
    {
        if (!update.title && !update.body && !update.status && !update.note && !update.ordinal)
        {
            return std::unexpected(Error{.code = 0, .message = "update_goal_stage: nothing to update"});
        }
        if (update.title && update.title->empty())
        {
            return std::unexpected(Error{.code = 0, .message = "update_goal_stage: title cannot be blanked out"});
        }
        if (update.note && !update.status)
        {
            return std::unexpected(Error{
                .code = 0, .message = "update_goal_stage: a stage note rides on a status change (a reopen needs one)"});
        }
        if (update.status && *update.status != "open" && *update.status != "passed")
        {
            return std::unexpected(Error{
                .code = 0, .message = "update_goal_stage: a stage moves to 'open' or 'passed' — got '" + *update.status + "'"});
        }
        // One transaction: every check below reads the same snapshot the
        // write lands on (update_goal's own reasoning).
        auto transaction = Transaction::begin(db);
        if (!transaction)
        {
            return std::unexpected(transaction.error());
        }
        // Existence checked first (same shape EndpointStore::update_endpoint
        // uses) — false means "no such stage," never conflated with a
        // successful no-op update.
        auto current = read_goal_stage(db, stage_id);
        if (!current)
        {
            return std::unexpected(current.error());
        }
        if (!*current)
        {
            return false;
        }
        const GoalStageRow& stage = **current;

        // The ordinal — only a real change is
        // checked and written; only a planned stage changes its kind (lane /
        // ordered) or number; a number held by another ordered stage of the
        // goal is reorder's job, never a silent duplicate.
        const bool ordinal_changes = update.ordinal && *update.ordinal != stage.ordinal;
        std::optional<std::int64_t> effective_ordinal = stage.ordinal;
        if (ordinal_changes)
        {
            if (stage.status != "planned")
            {
                return std::unexpected(Error{
                    .code = 0, .message = "a stage changes its kind or number only while planned (it is " + stage.status + ")"});
            }
            if (const auto& wanted = *update.ordinal; wanted)
            {
                auto siblings = read_goal_stages(db, stage.goal_id);
                if (!siblings)
                {
                    return std::unexpected(siblings.error());
                }
                for (const auto& sibling : *siblings)
                {
                    if (sibling.stage_id != stage.stage_id && sibling.ordinal == wanted)
                    {
                        return std::unexpected(Error{
                            .code = 0,
                            .message = "stage " + std::to_string(*wanted) + " is taken by " + sibling.title + " — use reorder"});
                    }
                }
            }
            effective_ordinal = *update.ordinal;
        }

        std::string set_clause;
        if (update.status)
        {
            const std::string& from = stage.status;
            const std::string& to = *update.status;
            if (from == "planned" && to == "open")
            {
                // Same rule, applied to the number this call leaves the stage with.
                if (auto r = check_stage_can_open(db, stage.goal_id, stage.stage_id, effective_ordinal); !r)
                {
                    return std::unexpected(r.error());
                }
                set_clause = ", status = 'open', opened_at = {NOW}";
            }
            else if (from == "open" && to == "passed")
            {
                auto members = stage_members(db, stage_id);
                if (!members)
                {
                    return std::unexpected(members.error());
                }
                auto gates = compute_stage_gates(db, stage_id, *members);
                if (!gates)
                {
                    return std::unexpected(gates.error());
                }
                std::vector<std::string> reasons = failing_gates(*gates);
                auto approval = find_maintainer_approval(db, "stage", stage_id);
                if (!approval)
                {
                    return std::unexpected(approval.error());
                }
                if (!*approval)
                {
                    reasons.push_back("no approve review on the stage from a Maintainer-or-above");
                }
                if (!reasons.empty())
                {
                    return std::unexpected(Error{
                        .code = 0,
                        .message = "stage " + stage_label(stage.title, stage.ordinal) + " can't pass yet — " + join_reasons(reasons)});
                }
                set_clause = ", status = 'passed', passed_at = {NOW}, closed_at = {NOW}";
            }
            else if (from == "passed" && to == "open")
            {
                if (!update.note || update.note->empty())
                {
                    return std::unexpected(Error{
                        .code = 0, .message = "reopening a passed stage needs a note saying why — it lands in the stage's close note"});
                }
                if (stage.ordinal)
                {
                    auto siblings = read_goal_stages(db, stage.goal_id);
                    if (!siblings)
                    {
                        return std::unexpected(siblings.error());
                    }
                    for (const auto& sibling : *siblings)
                    {
                        if (sibling.stage_id != stage.stage_id && sibling.ordinal && *sibling.ordinal > *stage.ordinal &&
                            sibling.status == "open")
                        {
                            return std::unexpected(Error{
                                .code = 0,
                                .message = "stage " + stage_label(sibling.title, sibling.ordinal) +
                                    " is open — a stage reopens only while no later ordered stage is open"});
                        }
                    }
                }
                set_clause = ", status = 'open', passed_at = NULL, closed_at = NULL, close_note = ?";
            }
            else
            {
                return std::unexpected(Error{
                    .code = 0,
                    .message = "stage " + stage_label(stage.title, stage.ordinal) + " can't move " + from + " → " + to +
                        " (planned → open → passed; a passed stage reopens to open with a note)"});
            }
            if (auto r = record_edit_history(
                    db, "stage", stage_id, "status", stage.status, update.edited_by,
                    update.note ? std::optional<std::string_view>(*update.note) : std::nullopt);
                !r)
            {
                return std::unexpected(r.error());
            }
        }
        // The title / body trail — one row per
        // field whose value actually changes, the old value kept.
        const bool title_changes = update.title && *update.title != stage.title;
        const bool body_changes = update.body && *update.body != stage.body;
        if (title_changes)
        {
            if (auto r = record_edit_history(db, "stage", stage_id, "title", stage.title, update.edited_by); !r)
            {
                return std::unexpected(r.error());
            }
        }
        if (body_changes)
        {
            if (auto r = record_edit_history(db, "stage", stage_id, "body", stage.body, update.edited_by); !r)
            {
                return std::unexpected(r.error());
            }
        }
        if (ordinal_changes)
        {
            if (auto r = record_ordinal_edit(db, stage_id, stage.ordinal, effective_ordinal, update.edited_by); !r)
            {
                return std::unexpected(r.error());
            }
        }
        if (update.title)
        {
            set_clause += ", title = ?";
        }
        if (update.body)
        {
            set_clause += ", body = ?";
        }
        if (ordinal_changes)
        {
            set_clause += ", ordinal = ?";
        }
        auto stmt = Statement::create(
            db, "UPDATE goal_stage SET updated_at = {NOW}" + set_clause + " WHERE stage_id = ?");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        int bind_index = 1;
        if (update.status && stage.status == "passed")
        {
            if (auto r = stmt->bind(bind_index++, *update.note); !r)
            {
                return std::unexpected(r.error());
            }
        }
        if (update.title)
        {
            if (auto r = stmt->bind(bind_index++, *update.title); !r)
            {
                return std::unexpected(r.error());
            }
        }
        if (update.body)
        {
            if (auto r = bind_text_or_null(*stmt, bind_index++, *update.body); !r)
            {
                return std::unexpected(r.error());
            }
        }
        if (ordinal_changes)
        {
            if (auto r = bind_int_or_null(*stmt, bind_index++, effective_ordinal); !r)
            {
                return std::unexpected(r.error());
            }
        }
        if (auto r = stmt->bind(bind_index, stage_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = stmt->step(); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = transaction->commit(); !r)
        {
            return std::unexpected(r.error());
        }
        return true;
    }

    std::expected<void, Error> reorder_goal_stages(
        Database& db, std::string_view goal_id, const std::vector<std::string>& stage_ids, std::optional<std::int64_t> edited_by)
    {
        // validate everything against one
        // snapshot, then write — a refusal returns before the first UPDATE,
        // and the uncommitted transaction rolls back whatever ran.
        auto transaction = Transaction::begin(db);
        if (!transaction)
        {
            return std::unexpected(transaction.error());
        }
        auto goal_exists = row_exists(db, "SELECT 1 FROM goal WHERE goal_id = ?", goal_id);
        if (!goal_exists)
        {
            return std::unexpected(goal_exists.error());
        }
        if (!*goal_exists)
        {
            return std::unexpected(Error{.code = 0, .message = "goal_id: no goal with id `" + std::string(goal_id) + "`"});
        }
        auto stages = read_goal_stages(db, goal_id); // ordered first (by ordinal), then the lanes
        if (!stages)
        {
            return std::unexpected(stages.error());
        }
        std::vector<const GoalStageRow*> ordered; // the goal's ordered stages, current order
        std::unordered_map<std::string, const GoalStageRow*> by_id;
        for (const auto& stage : *stages)
        {
            by_id.emplace(stage.stage_id, &stage);
            if (stage.ordinal)
            {
                ordered.push_back(&stage);
            }
        }
        std::vector<const GoalStageRow*> wanted;
        std::unordered_set<std::string> seen;
        for (const auto& id : stage_ids)
        {
            auto found = by_id.find(id);
            if (found == by_id.end())
            {
                return std::unexpected(Error{.code = 0, .message = "stage_id `" + id + "` is not a stage of this goal"});
            }
            const GoalStageRow& stage = *found->second;
            if (!stage.ordinal)
            {
                return std::unexpected(Error{
                    .code = 0,
                    .message = "stage " + stage_label(stage.title, stage.ordinal) +
                        " is a lane — the order lists the ordered stages only (lanes are untouched)"});
            }
            if (!seen.insert(id).second)
            {
                return std::unexpected(Error{.code = 0, .message = "stage " + stage_label(stage.title, stage.ordinal) + " is listed twice"});
            }
            wanted.push_back(&stage);
        }
        for (const auto* stage : ordered)
        {
            if (!seen.contains(stage->stage_id))
            {
                return std::unexpected(Error{
                    .code = 0,
                    .message = "the order must list every ordered stage of the goal — missing " + stage_label(stage->title, stage->ordinal)});
            }
        }
        // Every id is a distinct ordered stage of the goal and none is
        // missing, so `wanted` is a permutation of `ordered`. An open or
        // passed stage keeps its place; planned ones move around it.
        for (std::size_t i = 0; i < ordered.size(); ++i)
        {
            const GoalStageRow* fixed = ordered[i];
            if (fixed->status != "planned" && wanted[i] != fixed)
            {
                return std::unexpected(Error{
                    .code = 0,
                    .message = "stage " + stage_label(fixed->title, fixed->ordinal) + " is " + fixed->status +
                        " — an open or passed stage keeps its place in the order; only planned stages move around it"});
            }
        }
        auto update = Statement::create(db, "UPDATE goal_stage SET ordinal = ?, updated_at = {NOW} WHERE stage_id = ?");
        if (!update)
        {
            return std::unexpected(update.error());
        }
        for (std::size_t i = 0; i < wanted.size(); ++i)
        {
            const GoalStageRow& stage = *wanted[i];
            const std::int64_t number = static_cast<std::int64_t>(i) + 1;
            if (stage.ordinal == number)
            {
                continue;
            }
            if (auto r = record_ordinal_edit(db, stage.stage_id, stage.ordinal, number, edited_by); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = update->reset(); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = update->bind(1, number); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = update->bind(2, std::string_view(stage.stage_id)); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = update->step(); !r)
            {
                return std::unexpected(r.error());
            }
        }
        if (auto r = transaction->commit(); !r)
        {
            return std::unexpected(r.error());
        }
        return {};
    }

    namespace
    {
        // "1 plan", "2 plans" — the count half of a delete refusal.
        [[nodiscard]] std::string counted(std::size_t n, std::string_view noun)
        {
            return std::to_string(n) + " " + std::string(noun) + (n == 1 ? "" : "s");
        }

        // The first column of every row `sql` selects for `id`, joined ", ".
        [[nodiscard]] std::expected<std::pair<std::size_t, std::string>, Error> titles_for(Database& db, const char* sql, std::string_view id)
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
            std::size_t count = 0;
            std::string joined;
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
                joined += (count++ == 0 ? "" : ", ") + stmt->column_text(0);
            }
            return std::pair{count, joined};
        }
    } // namespace

    std::expected<void, Error> delete_goal_stage(Database& db, std::string_view stage_id, std::optional<std::int64_t> edited_by)
    {
        auto transaction = Transaction::begin(db);
        if (!transaction)
        {
            return std::unexpected(transaction.error());
        }
        auto current = read_goal_stage(db, stage_id);
        if (!current)
        {
            return std::unexpected(current.error());
        }
        if (!*current)
        {
            return std::unexpected(Error{.code = 0, .message = "stage_id: no stage with id `" + std::string(stage_id) + "`"});
        }
        const GoalStageRow& stage = **current;
        if (stage.status != "planned")
        {
            return std::unexpected(Error{
                .code = 0,
                .message = "stage " + stage_label(stage.title, stage.ordinal) + " is " + stage.status + " — only a planned stage is removed"});
        }
        // Every row that points at the stage blocks, whatever its status:
        // plan.stage_id / task.stage_id are real FKs, and a manual gate is a
        // person's written check a removal must not drop silently.
        auto plans = titles_for(db, "SELECT title FROM plan WHERE stage_id = ? ORDER BY created_at, plan_id", stage_id);
        if (!plans)
        {
            return std::unexpected(plans.error());
        }
        auto tasks = titles_for(db, "SELECT title FROM task WHERE stage_id = ? ORDER BY created_at, task_id", stage_id);
        if (!tasks)
        {
            return std::unexpected(tasks.error());
        }
        auto manual = titles_for(
            db, "SELECT title FROM goal_gate WHERE stage_id = ? AND kind = 'manual' ORDER BY (ordinal IS NULL), ordinal, created_at, {SEQ}",
            stage_id);
        if (!manual)
        {
            return std::unexpected(manual.error());
        }
        std::vector<std::string> blockers;
        if (plans->first > 0)
        {
            blockers.push_back(counted(plans->first, "plan") + " still bound (" + plans->second + ")");
        }
        if (tasks->first > 0)
        {
            blockers.push_back(counted(tasks->first, "task") + " still bound (" + tasks->second + ")");
        }
        if (manual->first > 0)
        {
            blockers.push_back(counted(manual->first, "manual check") + " (" + manual->second + ")");
        }
        if (!blockers.empty())
        {
            return std::unexpected(Error{
                .code = 0, .message = "stage " + stage_label(stage.title, stage.ordinal) + " can't be removed — " + join_reasons(blockers)});
        }
        if (auto r = delete_stage_gate_rows(db, stage_id); !r)
        {
            return std::unexpected(r.error());
        }
        const std::string reason = "stage " + stage.stage_id;
        if (auto r = record_edit_history(db, "goal", stage.goal_id, "stage_removed", stage.title, edited_by, std::optional<std::string_view>(reason));
            !r)
        {
            return std::unexpected(r.error());
        }
        auto stmt = Statement::create(db, "DELETE FROM goal_stage WHERE stage_id = ?");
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
        if (auto r = transaction->commit(); !r)
        {
            return std::unexpected(r.error());
        }
        return {};
    }

    namespace
    {
        // The manual gate a rename / removal acts on, inside the caller's
        // transaction: missing and computed rows refuse with the gate
        // store's own wording (ApiRoutes maps "no ... with id" to 404 and the
        // rest to 409).
        [[nodiscard]] std::expected<GoalGateRow, Error> manual_gate_for_edit(Database& db, std::string_view gate_id, std::string_view verb)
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
                    .code = 0,
                    .message = "gate: " + (*gate)->kind + " is computed on read — only a manual gate is " + std::string(verb)});
            }
            return **gate;
        }

        // The gate's scope in work_edit_history: its stage, else its release.
        [[nodiscard]] std::expected<void, Error> record_gate_edit(
            Database& db, const GoalGateRow& gate, std::string_view field_name, std::optional<std::int64_t> edited_by)
        {
            const bool staged = !gate.stage_id.empty();
            const std::string reason = "gate " + gate.gate_id;
            return record_edit_history(
                db, staged ? "stage" : "goal", staged ? gate.stage_id : gate.goal_id, field_name, gate.title, edited_by,
                std::optional<std::string_view>(reason));
        }
    } // namespace

    std::expected<void, Error> rename_goal_gate(
        Database& db, std::string_view gate_id, std::string_view title, std::optional<std::int64_t> edited_by)
    {
        if (title.empty())
        {
            return std::unexpected(Error{.code = 0, .message = "gate: a gate needs a title"});
        }
        auto transaction = Transaction::begin(db);
        if (!transaction)
        {
            return std::unexpected(transaction.error());
        }
        auto gate = manual_gate_for_edit(db, gate_id, "renamed");
        if (!gate)
        {
            return std::unexpected(gate.error());
        }
        if (gate->title == title)
        {
            return {};
        }
        if (auto r = record_gate_edit(db, *gate, "gate_title", edited_by); !r)
        {
            return std::unexpected(r.error());
        }
        auto stmt = Statement::create(db, "UPDATE goal_gate SET title = ? WHERE gate_id = ?");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = stmt->bind(1, title); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = stmt->bind(2, gate_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = stmt->step(); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = transaction->commit(); !r)
        {
            return std::unexpected(r.error());
        }
        return {};
    }

    std::expected<void, Error> delete_goal_gate(Database& db, std::string_view gate_id, std::optional<std::int64_t> edited_by)
    {
        auto transaction = Transaction::begin(db);
        if (!transaction)
        {
            return std::unexpected(transaction.error());
        }
        auto gate = manual_gate_for_edit(db, gate_id, "removed");
        if (!gate)
        {
            return std::unexpected(gate.error());
        }
        if (auto r = record_gate_edit(db, *gate, "gate_removed", edited_by); !r)
        {
            return std::unexpected(r.error());
        }
        auto stmt = Statement::create(db, "DELETE FROM goal_gate WHERE gate_id = ?");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = stmt->bind(1, gate_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = stmt->step(); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = transaction->commit(); !r)
        {
            return std::unexpected(r.error());
        }
        return {};
    }

    std::expected<void, Error> update_goal(Database& db, std::string_view goal_id, const GoalUpdate& update)
    {
        if (!update.status && !update.ordinal && !update.note && !update.tag && !update.release_note && !update.title && !update.summary)
        {
            return std::unexpected(Error{.code = 0, .message = "update_goal: nothing to update"});
        }
        if (update.title && update.title->empty())
        {
            return std::unexpected(Error{.code = 0, .message = "update_goal: a goal needs a title"});
        }

        // compute_goal_contributions must run INSIDE the transaction, not
        // BEFORE Transaction::begin on the reasoning that it's a read-only
        // scan that shouldn't need the write lock.
        // Running it earlier breaks real atomicity, not just an optimization trade: the
        // blocker-check and the UPDATE below must be ONE indivisible
        // operation, because the check's whole PURPOSE is to gate the
        // write — a task could be reopened by another writer in the gap
        // between an unlocked check and a later lock acquisition, with
        // nothing here re-validating once inside the transaction, letting
        // a goal reach "reached" despite a real open blocker that existed
        // for the entire window that matters. Inside the
        // transaction the one-continuous-write-lock shape holds.
        // update_goal is a low-frequency, human-driven operation
        // (never called on every session spawn), so the lock-hold-time argument
        // for narrowing the lock elsewhere does not
        // apply here, and correctness wins over it regardless.
        // The stage, gate and approval checks below run inside
        // the same transaction for the same reason.
        auto transaction = Transaction::begin(db);
        if (!transaction)
        {
            return std::unexpected(transaction.error());
        }
        auto current_status = read_current_value(db, "SELECT status FROM goal WHERE goal_id = ?", goal_id);
        if (!current_status)
        {
            return std::unexpected(current_status.error());
        }
        if (current_status->empty())
        {
            return std::unexpected(Error{.code = 0, .message = "update_goal: no goal with id `" + std::string(goal_id) + "`"});
        }
        const std::string from = *current_status;
        const bool status_changes = update.status && *update.status != from;
        const std::string tip_sha = update.tip_sha.value_or(std::string{});

        // v101 release lifecycle: frozen is entered only from current, and
        // left (to current/planned) only with a note.
        if (status_changes && *update.status == "frozen" && from != "current")
        {
            return std::unexpected(Error{
                .code = 0, .message = "only a current release can be frozen — this goal is " + from});
        }
        if (status_changes && from == "frozen" && (*update.status == "current" || *update.status == "planned") &&
            (!update.note || update.note->empty()))
        {
            return std::unexpected(Error{
                .code = 0, .message = "unfreezing a release needs a note saying why it takes new members again"});
        }
        // The reverse of "Open release" leaves no stage
        // open under a planned release (a stage opens only inside an open
        // one). planned → current is unchanged.
        if (status_changes && from == "current" && *update.status == "planned")
        {
            auto stages = read_goal_stages(db, goal_id);
            if (!stages)
            {
                return std::unexpected(stages.error());
            }
            for (const auto& stage : *stages)
            {
                if (stage.status == "open")
                {
                    return std::unexpected(Error{
                        .code = 0, .message = "a release goes back to planned only while no stage is open — " + stage.title + " is open"});
                }
            }
        }

        if (update.status && *update.status == "reached")
        {
            // The close discipline, one tier up: a goal isn't reached
            // while an unsplit member plan is still open, OR a split
            // plan has open tasks staged in THIS goal's own subset — an
            // ACTIVE split plan whose subset here is already all-done no
            // longer blocks (the payoff: a goal can reach while a plan
            // keeps working its NEXT goal's stage in the background).
            // Superseded/abandoned/cancelled members don't block either way.
            auto workspace_id = goal_workspace_id(db, goal_id);
            if (!workspace_id)
            {
                return std::unexpected(workspace_id.error());
            }
            auto scan = compute_goal_contributions(db, *workspace_id);
            if (!scan)
            {
                return std::unexpected(scan.error());
            }
            const WorkMembership membership = membership_of(*scan);
            std::vector<std::string> reasons;
            auto found = scan->goals.find(std::string(goal_id));
            if (found != scan->goals.end() && !found->second.open_blockers.empty())
            {
                std::string blockers;
                for (const auto& title : found->second.open_blockers)
                {
                    blockers += (blockers.empty() ? "" : "; ") + title;
                }
                reasons.push_back("a goal isn't reached while member plans are open — close or descope them first: " + blockers);
            }
            // Every stage passed (and not red after pass) — a
            // goal with zero stages skips this.
            auto stages = evaluated_goal_stages(db, goal_id, membership);
            if (!stages)
            {
                return std::unexpected(stages.error());
            }
            for (const auto& stage : *stages)
            {
                auto rolled_up = stage_passed_state(stage);
                if (rolled_up.state != "green")
                {
                    reasons.push_back(rolled_up.detail);
                }
            }
            // Every release-scope gate (members_done is the member rule
            // above, reported once).
            auto gates = compute_release_gates(db, goal_id, tip_sha, members_or_empty(membership.goals, std::string(goal_id)));
            if (!gates)
            {
                return std::unexpected(gates.error());
            }
            for (auto& reason : failing_gates(*gates, "members_done"))
            {
                reasons.push_back(std::move(reason));
            }
            auto approval = find_maintainer_approval(db, "goal", goal_id);
            if (!approval)
            {
                return std::unexpected(approval.error());
            }
            if (!*approval)
            {
                reasons.push_back("no approve review on the release from a Maintainer-or-above");
            }
            if (!reasons.empty())
            {
                return std::unexpected(Error{.code = 0, .message = join_reasons(reasons)});
            }
        }
        if (update.status && *update.status == "dropped" && (!update.note || update.note->empty()))
        {
            return std::unexpected(Error{
                .code = 0, .message = "dropping a goal needs a note saying why — goals die for reasons worth recording"});
        }
        if (status_changes)
        {
            if (auto r = record_edit_history(
                    db, "goal", goal_id, "status", from, update.edited_by,
                    update.note ? std::optional<std::string_view>(*update.note) : std::nullopt);
                !r)
            {
                return std::unexpected(r.error());
            }
        }

        // A goal's title / summary (the builder's
        // header edit). The old value goes to the trail (work_edit_history,
        // entity 'goal') only when it actually changes; work_fts follows.
        if (update.title || update.summary)
        {
            auto stmt = Statement::create(db, "SELECT title, COALESCE(summary, '') FROM goal WHERE goal_id = ?");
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
            if (*row)
            {
                const std::string old_title = stmt->column_text(0);
                const std::string old_summary = stmt->column_text(1);
                if (update.title && *update.title != old_title)
                {
                    if (auto r = record_edit_history(db, "goal", goal_id, "title", old_title, update.edited_by); !r)
                    {
                        return std::unexpected(r.error());
                    }
                }
                if (update.summary && *update.summary != old_summary)
                {
                    if (auto r = record_edit_history(db, "goal", goal_id, "summary", old_summary, update.edited_by); !r)
                    {
                        return std::unexpected(r.error());
                    }
                }
                if (auto r = update_work_fts(
                        db, "goal", goal_id, update.title ? *update.title : old_title, update.summary ? *update.summary : old_summary);
                    !r)
                {
                    return std::unexpected(r.error());
                }
            }
        }

        std::string sql = "UPDATE goal SET updated_at = {NOW}";
        if (update.title)
        {
            sql += ", title = ?";
        }
        if (update.summary)
        {
            sql += ", summary = ?";
        }
        if (update.status)
        {
            sql += ", status = ?";
            const bool closing = *update.status == "reached" || *update.status == "dropped";
            sql += closing ? ", closed_at = {NOW}" : ", closed_at = NULL";
            if (status_changes && *update.status == "frozen")
            {
                sql += ", frozen_at = {NOW}";
            }
            else if (status_changes && from == "frozen" && (*update.status == "current" || *update.status == "planned"))
            {
                sql += ", frozen_at = NULL";
            }
            if (*update.status == "reached")
            {
                sql += ", released_sha = ?";
            }
        }
        if (update.note)
        {
            sql += ", close_note = ?";
        }
        if (update.ordinal)
        {
            sql += ", ordinal = ?";
        }
        if (update.tag)
        {
            sql += ", tag = ?";
        }
        if (update.release_note)
        {
            sql += ", release_note = ?";
        }
        sql += " WHERE goal_id = ?";
        auto stmt = Statement::create(db, sql);
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        int bind_index = 1;
        if (update.title)
        {
            if (auto r = stmt->bind(bind_index++, *update.title); !r)
            {
                return std::unexpected(r.error());
            }
        }
        if (update.summary)
        {
            if (auto r = bind_text_or_null(*stmt, bind_index++, *update.summary); !r)
            {
                return std::unexpected(r.error());
            }
        }
        if (update.status)
        {
            if (auto r = stmt->bind(bind_index++, *update.status); !r)
            {
                return std::unexpected(r.error());
            }
            if (*update.status == "reached")
            {
                if (auto r = bind_text_or_null(*stmt, bind_index++, tip_sha); !r)
                {
                    return std::unexpected(r.error());
                }
            }
        }
        if (update.note)
        {
            if (auto r = stmt->bind(bind_index++, *update.note); !r)
            {
                return std::unexpected(r.error());
            }
        }
        if (update.ordinal)
        {
            if (auto r = stmt->bind(bind_index++, *update.ordinal); !r)
            {
                return std::unexpected(r.error());
            }
        }
        if (update.tag)
        {
            if (auto r = bind_text_or_null(*stmt, bind_index++, *update.tag); !r)
            {
                return std::unexpected(r.error());
            }
        }
        if (update.release_note)
        {
            if (auto r = bind_text_or_null(*stmt, bind_index++, *update.release_note); !r)
            {
                return std::unexpected(r.error());
            }
        }
        if (auto r = stmt->bind(bind_index, goal_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = stmt->step(); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = transaction->commit(); !r)
        {
            return std::unexpected(r.error());
        }
        return {};
    }

    std::expected<std::vector<GoalOverview>, Error> list_goals(
        Database& db, std::int64_t workspace_id, std::string_view tip_sha, WorkMembership* membership_out)
    {
        auto contributions = compute_goal_contributions(db, workspace_id);
        if (!contributions)
        {
            return std::unexpected(contributions.error());
        }
        const WorkMembership membership = membership_of(*contributions);
        if (membership_out != nullptr)
        {
            *membership_out = membership;
        }

        auto stmt = Statement::create(
            db,
            "SELECT goal_id, title, COALESCE(summary, ''), status, ordinal, COALESCE(created_at, ''), "
            "COALESCE(updated_at, ''), COALESCE(closed_at, ''), COALESCE(close_note, ''), workspace_id, "
            "COALESCE(tag, ''), COALESCE(release_note, ''), COALESCE(released_sha, ''), COALESCE(frozen_at, '') "
            "FROM goal WHERE workspace_id = ? ORDER BY ordinal, created_at, goal_id");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = stmt->bind(1, workspace_id); !r)
        {
            return std::unexpected(r.error());
        }
        std::vector<GoalOverview> out;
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
            auto found = contributions->goals.find(stmt->column_text(0));
            const bool has_contribution = found != contributions->goals.end();
            GoalOverview goal{
                .goal_id = stmt->column_text(0),
                .title = stmt->column_text(1),
                .summary = stmt->column_text(2),
                .status = stmt->column_text(3),
                .ordinal = std::nullopt,
                .created_at = stmt->column_text(5),
                .updated_at = stmt->column_text(6),
                .closed_at = stmt->column_text(7),
                .close_note = stmt->column_text(8),
                .workspace_id = stmt->column_int64(9),
                .plan_total = has_contribution ? found->second.plan_total : 0,
                .plan_done = has_contribution ? found->second.plan_done : 0,
                .loose_task_total = has_contribution ? found->second.loose_task_total : 0,
                .loose_task_done = has_contribution ? found->second.loose_task_done : 0,
                .stages = {},
                .tag = stmt->column_text(10),
                .release_note = stmt->column_text(11),
                .released_sha = stmt->column_text(12),
                .frozen_at = stmt->column_text(13),
            };
            if (!stmt->column_is_null(4))
            {
                goal.ordinal = stmt->column_int64(4);
            }
            out.push_back(std::move(goal));
        }
        // Each goal's own stages — the N+1-is-fine-at-
        // dogfood-scale convention this file already follows for
        // links/edit_history elsewhere. v101: plus the evaluated gates, the
        // synthesized stage roll-up, the reviews and the change counts —
        // all read-only, one membership scan for the whole workspace.
        for (auto& goal : out)
        {
            auto stages = evaluated_goal_stages(db, goal.goal_id, membership);
            if (!stages)
            {
                return std::unexpected(stages.error());
            }
            goal.stages = std::move(*stages);
            for (const auto& stage : goal.stages)
            {
                goal.stage_passed.push_back(stage_passed_state(stage));
            }
            auto gates = compute_release_gates(db, goal.goal_id, tip_sha, members_or_empty(membership.goals, goal.goal_id));
            if (!gates)
            {
                return std::unexpected(gates.error());
            }
            goal.gates = std::move(*gates);
            auto reviews = summarize_reviews(db, "goal", goal.goal_id);
            if (!reviews)
            {
                return std::unexpected(reviews.error());
            }
            goal.reviews = std::move(*reviews);
            auto counts = count_changes_by_goal(db, goal.goal_id);
            if (!counts)
            {
                return std::unexpected(counts.error());
            }
            goal.change_counts = *counts;
        }
        return out;
    }

    std::expected<std::vector<std::string>, Error> add_tasks(
        Database& db,
        std::optional<std::string_view> plan_id,
        const std::vector<TaskDraft>& tasks,
        const WorkProvenance& provenance)
    {
        if (tasks.empty())
        {
            return std::unexpected(Error{.code = 0, .message = "add_tasks: no tasks given"});
        }

        auto transaction = Transaction::begin(db);
        if (!transaction)
        {
            return std::unexpected(transaction.error());
        }

        WorkProvenance effective = provenance;
        std::optional<std::int64_t> next_ordinal;
        if (plan_id)
        {
            // A plan's tasks live in the plan's workspace, full stop — the
            // caller's own scope resolution can't override where the
            // container already is.
            auto plan_workspace = Statement::create(db, "SELECT workspace_id FROM plan WHERE plan_id = ?");
            if (!plan_workspace)
            {
                return std::unexpected(plan_workspace.error());
            }
            if (auto r = plan_workspace->bind(1, *plan_id); !r)
            {
                return std::unexpected(r.error());
            }
            auto plan_row = plan_workspace->step();
            if (!plan_row)
            {
                return std::unexpected(plan_row.error());
            }
            if (!*plan_row)
            {
                return std::unexpected(Error{.code = 0, .message = "add_tasks: no plan with id `" + std::string(*plan_id) + "`"});
            }
            effective.workspace_id = plan_workspace->column_int64(0);

            auto max_stmt = Statement::create(db, "SELECT COALESCE(MAX(ordinal) + 1, 0) FROM task WHERE plan_id = ?");
            if (!max_stmt)
            {
                return std::unexpected(max_stmt.error());
            }
            if (auto r = max_stmt->bind(1, *plan_id); !r)
            {
                return std::unexpected(r.error());
            }
            auto row = max_stmt->step();
            if (!row)
            {
                return std::unexpected(row.error());
            }
            next_ordinal = max_stmt->column_int64(0);
        }

        std::vector<std::string> task_ids;
        task_ids.reserve(tasks.size());
        for (const auto& draft : tasks)
        {
            auto task_id = insert_task(db, plan_id, draft, next_ordinal, effective);
            if (!task_id)
            {
                return std::unexpected(task_id.error());
            }
            task_ids.push_back(*task_id);
            if (next_ordinal)
            {
                ++*next_ordinal;
            }
        }

        // Appending tasks changes what the plan's board shows — its
        // updated_at should say so (list_plans orders by it).
        if (plan_id)
        {
            if (auto r = touch_plan_updated_at(db, *plan_id); !r)
            {
                return std::unexpected(r.error());
            }
        }

        if (auto r = transaction->commit(); !r)
        {
            return std::unexpected(r.error());
        }
        return task_ids;
    }

    std::expected<void, Error> update_task(Database& db, std::string_view task_id, const TaskUpdate& update)
    {
        if (!update.status && !update.note && !update.priority && update.links.empty() && update.unlinks.empty() && !update.goal_id &&
            !update.stage_id && !update.title && !update.body && !update.plan_id)
        {
            return std::unexpected(Error{.code = 0, .message = "update_task: nothing to update"});
        }
        if (update.priority)
        {
            if (auto r = validate_priority(*update.priority); !r)
            {
                return r;
            }
        }
        // Only a waits_on link can be removed -- refused before
        // anything is read or written.
        for (const auto& link : update.unlinks)
        {
            if (auto r = check_link_removable(link); !r)
            {
                return r;
            }
        }
        // A task always needs a title — create_plan/insert_task's
        // own rule, extended to edits (clearing it entirely would leave a
        // nameless row nothing else in this codebase expects).
        if (update.title && update.title->empty())
        {
            return std::unexpected(Error{.code = 0, .message = "update_task: title cannot be cleared to empty — a task always needs one"});
        }
        // v135: a kind / headline describes THIS call's note.
        if (auto typed = check_note_type_rides_on_note(
                "update_task", update.note, update.note_is_attestation, update.note_kind, update.note_title);
            !typed)
        {
            return typed;
        }

        // The goal_id/plan_id/
        // stage_id existence-and-validation reads below used to run BEFORE
        // this BEGIN IMMEDIATE — a real TOCTOU (for example, a
        // goal/plan/stage could be deleted or renamed between the check
        // here and the UPDATE further down, which would otherwise run
        // against a target this call already "validated" out from under
        // it). Moving Transaction::begin up to here means every read from
        // this point on sees one stable, lock-protected snapshot for the
        // rest of the call — this is the fix (this same
        // plan's update_goal) got backwards by moving a read the OTHER way,
        // outside a transaction; this is deliberately the opposite move.
        auto transaction = Transaction::begin(db);
        if (!transaction)
        {
            return std::unexpected(transaction.error());
        }

        if (update.goal_id && !update.goal_id->empty())
        {
            auto goal_exists = row_exists(db, "SELECT 1 FROM goal WHERE goal_id = ?", *update.goal_id);
            if (!goal_exists)
            {
                return std::unexpected(goal_exists.error());
            }
            if (!*goal_exists)
            {
                return std::unexpected(Error{.code = 0, .message = "goal_id: no goal with id `" + *update.goal_id + "`"});
            }
            // A frozen release takes no NEW member —
            // overriding to the goal the task already resolves to adds none.
            auto resolved = task_resolved_goal(db, task_id);
            if (!resolved)
            {
                return std::unexpected(resolved.error());
            }
            if (auto r = check_goal_accepts_member(db, *update.goal_id, *resolved); !r)
            {
                return std::unexpected(r.error());
            }
        }
        // Plan reassignment: empty detaches (no existence check needed —
        // there's nothing to validate about "no plan"); non-empty must
        // name a real plan, same style as goal_id's own validation above.
        if (update.plan_id && !update.plan_id->empty())
        {
            auto plan_exists = row_exists(db, "SELECT 1 FROM plan WHERE plan_id = ?", *update.plan_id);
            if (!plan_exists)
            {
                return std::unexpected(plan_exists.error());
            }
            if (!*plan_exists)
            {
                return std::unexpected(Error{.code = 0, .message = "plan_id: no plan with id `" + *update.plan_id + "`"});
            }
            if (auto r = check_task_reparent(db, task_id, *update.plan_id, update.goal_id, update.stage_id); !r)
            {
                return std::unexpected(r.error());
            }
        }
        // A non-empty stage_id override is validated against
        // this task's OWN resolved goal AS THIS UPDATE WOULD LEAVE IT —
        // its own goal_id if this call sets/keeps one, else its (new or
        // kept) plan's. Reads the task's CURRENT goal_id/plan_id since
        // either may be left untouched by this call (nullopt).
        if (update.stage_id && !update.stage_id->empty())
        {
            auto current = Statement::create(
                db, "SELECT COALESCE(goal_id, ''), COALESCE(plan_id, '') FROM task WHERE task_id = ?");
            if (!current)
            {
                return std::unexpected(current.error());
            }
            if (auto r = current->bind(1, task_id); !r)
            {
                return std::unexpected(r.error());
            }
            auto current_row = current->step();
            if (!current_row)
            {
                return std::unexpected(current_row.error());
            }
            if (!*current_row)
            {
                return std::unexpected(Error{.code = 0, .message = "update_task: no task with id `" + std::string(task_id) + "`"});
            }
            std::string effective_goal_id = update.goal_id ? *update.goal_id : current->column_text(0);
            if (effective_goal_id.empty())
            {
                const std::string effective_plan_id = update.plan_id ? *update.plan_id : current->column_text(1);
                if (!effective_plan_id.empty())
                {
                    auto looked_up = plan_goal_id(db, effective_plan_id);
                    if (!looked_up)
                    {
                        return std::unexpected(looked_up.error());
                    }
                    effective_goal_id = *looked_up;
                }
            }
            if (auto r = validate_stage_in_goal(db, *update.stage_id, effective_goal_id); !r)
            {
                return std::unexpected(r.error());
            }
            // A passed stage takes no new task (re-
            // stating the stage the task already carries binds nothing new).
            auto current_stage = read_current_value(db, "SELECT COALESCE(stage_id, '') FROM task WHERE task_id = ?", task_id);
            if (!current_stage)
            {
                return std::unexpected(current_stage.error());
            }
            if (*current_stage != *update.stage_id)
            {
                if (auto r = check_stage_accepts_binding(db, *update.stage_id); !r)
                {
                    return std::unexpected(r.error());
                }
            }
        }

        auto exists = row_exists(db, "SELECT 1 FROM task WHERE task_id = ?", task_id);
        if (!exists)
        {
            return std::unexpected(exists.error());
        }
        if (!*exists)
        {
            return std::unexpected(Error{.code = 0, .message = "update_task: no task with id `" + std::string(task_id) + "`"});
        }

        // waits_on removals go first --
        // ahead of the blocked rule below (a removed link no longer counts
        // as what the task is blocked ON) and ahead of insert_work_links (so
        // one call can replace a wrong link). A link the task does not
        // carry refuses the whole update; the transaction rolls back any
        // removal already made by this call.
        for (const auto& link : update.unlinks)
        {
            auto removed = delete_task_waits_on_link(db, task_id, link, update.edited_by);
            if (!removed)
            {
                return std::unexpected(removed.error());
            }
            if (!*removed)
            {
                return std::unexpected(Error{.code = 0, .message = waits_on_link_absent_message(link)});
            }
        }

        // Preserve the OLD value before either editable field's
        // write lands — read-then-record, ahead of the UPDATE below.
        if (update.title)
        {
            auto old_title = read_current_value(db, "SELECT title FROM task WHERE task_id = ?", task_id);
            if (!old_title)
            {
                return std::unexpected(old_title.error());
            }
            if (auto r = record_edit_history(db, "task", task_id, "title", *old_title, update.edited_by); !r)
            {
                return std::unexpected(r.error());
            }
        }
        if (update.body)
        {
            auto old_body = read_current_value(db, "SELECT COALESCE(body, '') FROM task WHERE task_id = ?", task_id);
            if (!old_body)
            {
                return std::unexpected(old_body.error());
            }
            if (auto r = record_edit_history(db, "task", task_id, "body", *old_body, update.edited_by); !r)
            {
                return std::unexpected(r.error());
            }
        }
        if (update.plan_id)
        {
            auto old_plan_id = read_current_value(db, "SELECT COALESCE(plan_id, '') FROM task WHERE task_id = ?", task_id);
            if (!old_plan_id)
            {
                return std::unexpected(old_plan_id.error());
            }
            if (auto r = record_edit_history(db, "task", task_id, "plan_id", *old_plan_id, update.edited_by); !r)
            {
                return std::unexpected(r.error());
            }
        }

        // Parking a task needs the reason /
        // the trigger that un-parks it, exactly like `blocked` needs what it
        // waits on; only an OPEN task (pending|in_progress|blocked) can be
        // parked (a done/cancelled task is re-opened first). Leaving or
        // entering `deferred` is a status change worth an edit-trail row, and
        // so is every other real status change.
        if (update.status)
        {
            auto old_status = read_current_value(db, "SELECT status FROM task WHERE task_id = ?", task_id);
            if (!old_status)
            {
                return std::unexpected(old_status.error());
            }
            const bool to_deferred = *update.status == "deferred";
            const bool from_deferred = *old_status == "deferred";
            if (to_deferred && !from_deferred)
            {
                if (!is_open_status(*old_status))
                {
                    return std::unexpected(Error{
                        .code = 0,
                        .message = "only an open task can be 'deferred' (not one already done or cancelled) -- this one is '" + *old_status +
                                   "'; re-open it first"});
                }
                if (!update.note || update.note_is_attestation || update.note->empty())
                {
                    return std::unexpected(Error{
                        .code = 0,
                        .message = "a task can only be 'deferred' WITH a reason: add a `note` saying why it is parked and what "
                                   "un-parks it"});
                }
            }
            if (*old_status != *update.status)
            {
                if (auto r = record_edit_history(db, "task", task_id, "status", *old_status, update.edited_by); !r)
                {
                    return std::unexpected(r.error());
                }
            }
        }

        if (update.status && *update.status == "blocked")
        {
            // ContextStream's "Blocked" is a bare flag; Kaarne's must say
            // what it's blocked ON — an edge or, failing that, a note.
            // The edge may arrive in this same call.
            // A QUESTION link satisfies it too — "blocked
            // awaiting a ruling" is the blocked state's most honest form.
            const bool link_in_this_call = std::any_of(
                update.links.begin(), update.links.end(),
                [](const WorkLink& l) { return l.relation == "blocks" || l.relation == "waits_on" || l.target_kind == "question"; });
            bool already_linked = false;
            if (!link_in_this_call)
            {
                auto blocks_stmt = Statement::create(
                    db,
                    "SELECT 1 FROM work_link WHERE owner_kind = 'task' AND owner_id = ? AND (relation IN ('blocks', 'waits_on') OR target_kind = 'question')");
                if (!blocks_stmt)
                {
                    return std::unexpected(blocks_stmt.error());
                }
                if (auto r = blocks_stmt->bind(1, task_id); !r)
                {
                    return std::unexpected(r.error());
                }
                auto row = blocks_stmt->step();
                if (!row)
                {
                    return std::unexpected(row.error());
                }
                already_linked = *row;
            }
            if (!link_in_this_call && !already_linked && (!update.note || update.note->empty()))
            {
                return std::unexpected(Error{
                    .code = 0,
                    .message = "a task can only be 'blocked' ON something: add a `blocks` link to the blocking task, a `waits_on` "
                               "link to what it waits on, or a note saying what it's waiting for"});
            }
        }

        std::string sql = "UPDATE task SET updated_at = {NOW}";
        if (update.status)
        {
            sql += ", status = ?";
            // done/cancelled are the two closed states; entering one
            // stamps closed_at, re-opening clears it (close_note stays —
            // an honest record of why it was once closed).
            // `deferred` is parked, not closed: closed_at stays NULL.
            sql += (is_open_status(*update.status) || *update.status == "deferred") ? ", closed_at = NULL" : ", closed_at = {NOW}";
        }
        // A tool-generated note never overwrites
        // close_note (see TaskUpdate::note_is_attestation).
        const bool note_is_attestation = update.note && update.note_is_attestation;
        // close_note is kept as the MIRROR of
        // the newest note (REST/dashboard/search/ledger read it); the note
        // itself is ALSO appended to the task's notes log below.
        // `note_appends` keeps an append-style caller's concatenated
        // close_note while logging only the new text.
        const bool note_appends = update.note && !note_is_attestation && update.note_appends;
        if (update.note && !note_is_attestation)
        {
            sql += note_appends ? ", close_note = CASE WHEN close_note IS NULL OR close_note = '' THEN ? "
                                  "ELSE close_note || ? || ? END"
                                : ", close_note = ?";
        }
        if (update.priority)
        {
            sql += ", priority = ?";
        }
        if (update.goal_id)
        {
            sql += update.goal_id->empty() ? ", goal_id = NULL" : ", goal_id = ?";
        }
        if (update.stage_id)
        {
            sql += update.stage_id->empty() ? ", stage_id = NULL" : ", stage_id = ?";
        }
        if (update.plan_id)
        {
            if (update.plan_id->empty())
            {
                // Detach — becomes a standalone loose task; ordinal
                // cleared too, matching a parentless todo's own shape
                // (add_tasks' nullopt-plan convention: ordinal NULL).
                sql += ", plan_id = NULL, ordinal = NULL";
            }
            else
            {
                // Reassign — append after the target plan's own current
                // maximum ordinal, add_tasks' own continuation rule for a
                // task joining a plan.
                sql += ", plan_id = ?, ordinal = (SELECT COALESCE(MAX(ordinal), -1) + 1 FROM task WHERE plan_id = ?)";
            }
        }
        if (update.title)
        {
            sql += ", title = ?";
        }
        if (update.body)
        {
            sql += ", body = ?";
        }
        sql += " WHERE task_id = ?";

        auto stmt = Statement::create(db, sql);
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        int bind_index = 1;
        if (update.status)
        {
            if (auto r = stmt->bind(bind_index++, *update.status); !r)
            {
                return std::unexpected(r.error());
            }
        }
        if (update.note && !note_is_attestation)
        {
            if (auto r = stmt->bind(bind_index++, *update.note); !r)
            {
                return std::unexpected(r.error());
            }
            if (note_appends)
            {
                // The "\n\n" separator is a bound text
                // parameter, not SQLite's char(10) (Postgres: 42883, char(n) is a
                // type there). Same bytes on both backends.
                if (auto r = stmt->bind(bind_index++, std::string_view("\n\n")); !r)
                {
                    return std::unexpected(r.error());
                }
                if (auto r = stmt->bind(bind_index++, *update.note); !r)
                {
                    return std::unexpected(r.error());
                }
            }
        }
        if (update.priority)
        {
            if (auto r = stmt->bind(bind_index++, static_cast<std::int64_t>(*update.priority)); !r)
            {
                return std::unexpected(r.error());
            }
        }
        if (update.goal_id && !update.goal_id->empty())
        {
            if (auto r = stmt->bind(bind_index++, *update.goal_id); !r)
            {
                return std::unexpected(r.error());
            }
        }
        if (update.stage_id && !update.stage_id->empty())
        {
            if (auto r = stmt->bind(bind_index++, *update.stage_id); !r)
            {
                return std::unexpected(r.error());
            }
        }
        if (update.plan_id && !update.plan_id->empty())
        {
            if (auto r = stmt->bind(bind_index++, *update.plan_id); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = stmt->bind(bind_index++, *update.plan_id); !r)
            {
                return std::unexpected(r.error());
            }
        }
        if (update.title)
        {
            if (auto r = stmt->bind(bind_index++, *update.title); !r)
            {
                return std::unexpected(r.error());
            }
        }
        if (update.body)
        {
            if (auto r = stmt->bind(bind_index++, *update.body); !r)
            {
                return std::unexpected(r.error());
            }
        }
        if (auto r = stmt->bind(bind_index, task_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = stmt->step(); !r)
        {
            return std::unexpected(r.error());
        }

        if (auto r = insert_work_links(db, "task", task_id, update.links, update.edited_by); !r)
        {
            return r;
        }

        // The notes log: one append-only
        // work_edit_history row per person/agent note (field "note", text
        // in `reason`), the same log a plan's notes already live in. An
        // empty note (a clear) says nothing and logs nothing.
        if (update.note && !note_is_attestation && !update.note->empty())
        {
            if (auto r = record_edit_history(
                    db, "task", task_id, kNoteField, "", update.edited_by, *update.note, update.note_kind, update.note_title);
                !r)
            {
                return std::unexpected(r.error());
            }
        }

        if (note_is_attestation)
        {
            // The tool line rides in `reason` (the
            // plan "note" rows' own carrier), old_value stays empty.
            if (auto r = record_edit_history(db, "task", task_id, kAttestationField, "", std::nullopt, *update.note); !r)
            {
                return std::unexpected(r.error());
            }
            // Bounded: a task built/tested dozens of times must not grow
            // its `editHistory` (returned on every list/get) without limit.
            auto prune = Statement::create(
                db,
                "DELETE FROM work_edit_history WHERE entity_kind = 'task' AND entity_id = ? AND field_name = ? AND {SEQ} NOT IN "
                "(SELECT {SEQ} FROM work_edit_history WHERE entity_kind = 'task' AND entity_id = ? AND field_name = ? "
                "ORDER BY edited_at DESC, {SEQ} DESC LIMIT 50)");
            if (!prune)
            {
                return std::unexpected(prune.error());
            }
            if (auto r = prune->bind(1, task_id); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = prune->bind(2, kAttestationField); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = prune->bind(3, task_id); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = prune->bind(4, kAttestationField); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = prune->step(); !r)
            {
                return std::unexpected(r.error());
            }
        }

        // work_fts stays in sync with whichever field(s) actually
        // changed — read the row's current (post-write) title/body rather
        // than re-deriving from `update`'s partial fields, so a
        // title-only edit still writes the UNCHANGED body back correctly.
        if (update.title || update.body)
        {
            auto current = Statement::create(db, "SELECT title, COALESCE(body, '') FROM task WHERE task_id = ?");
            if (!current)
            {
                return std::unexpected(current.error());
            }
            if (auto r = current->bind(1, task_id); !r)
            {
                return std::unexpected(r.error());
            }
            auto row = current->step();
            if (!row)
            {
                return std::unexpected(row.error());
            }
            if (*row)
            {
                if (auto r = update_work_fts(db, "task", task_id, current->column_text(0), current->column_text(1)); !r)
                {
                    return std::unexpected(r.error());
                }
            }
        }

        // closing the plan's last open task closes the plan —
        // same transaction, so the task and plan never disagree.
        if (update.status && (*update.status == "done" || *update.status == "cancelled" || *update.status == "deferred"))
        {
            if (auto r = auto_close_plan_if_complete(db, task_id, update.edited_by); !r)
            {
                return std::unexpected(r.error());
            }
        }

        if (auto r = transaction->commit(); !r)
        {
            return std::unexpected(r.error());
        }
        return {};
    }

    std::expected<void, Error> update_plan(Database& db, std::string_view plan_id, const PlanUpdate& update)
    {
        if (!update.status && !update.superseded_by && update.links.empty() && !update.goal_id && !update.stage_id &&
            !update.importance && !update.title && !update.summary && !update.doc_path && !update.note)
        {
            return std::unexpected(Error{.code = 0, .message = "update_plan: nothing to update"});
        }
        if (update.importance)
        {
            if (auto r = validate_priority(*update.importance); !r)
            {
                return r;
            }
        }
        // A plan always needs a title — create_plan's own rule,
        // extended to edits.
        if (update.title && update.title->empty())
        {
            return std::unexpected(Error{.code = 0, .message = "update_plan: title cannot be cleared to empty — a plan always needs one"});
        }
        // v135: a kind / headline describes THIS call's note.
        if (auto typed = check_note_type_rides_on_note("update_plan", update.note, false, update.note_kind, update.note_title); !typed)
        {
            return typed;
        }

        auto transaction = Transaction::begin(db);
        if (!transaction)
        {
            return std::unexpected(transaction.error());
        }

        auto exists = row_exists(db, "SELECT 1 FROM plan WHERE plan_id = ?", plan_id);
        if (!exists)
        {
            return std::unexpected(exists.error());
        }
        if (!*exists)
        {
            return std::unexpected(Error{.code = 0, .message = "update_plan: no plan with id `" + std::string(plan_id) + "`"});
        }

        // Preserve the OLD value before any of the three
        // content fields' write lands.
        if (update.title)
        {
            auto old_title = read_current_value(db, "SELECT title FROM plan WHERE plan_id = ?", plan_id);
            if (!old_title)
            {
                return std::unexpected(old_title.error());
            }
            if (auto r = record_edit_history(db, "plan", plan_id, "title", *old_title, update.edited_by); !r)
            {
                return std::unexpected(r.error());
            }
        }
        if (update.summary)
        {
            auto old_summary = read_current_value(db, "SELECT COALESCE(summary, '') FROM plan WHERE plan_id = ?", plan_id);
            if (!old_summary)
            {
                return std::unexpected(old_summary.error());
            }
            if (auto r = record_edit_history(db, "plan", plan_id, "summary", *old_summary, update.edited_by); !r)
            {
                return std::unexpected(r.error());
            }
        }
        if (update.doc_path)
        {
            auto old_doc_path = read_current_value(db, "SELECT COALESCE(doc_path, '') FROM plan WHERE plan_id = ?", plan_id);
            if (!old_doc_path)
            {
                return std::unexpected(old_doc_path.error());
            }
            if (auto r = record_edit_history(db, "plan", plan_id, "doc_path", *old_doc_path, update.edited_by); !r)
            {
                return std::unexpected(r.error());
            }
        }
        // A note is never an overwrite of a previous
        // value (there is no plan column it lands on), so unlike title/
        // summary/doc_path above this writes ONE MORE work_edit_history
        // row per call rather than recording the value it's replacing —
        // old_value stays empty, the note text itself is this row's
        // `reason`. The UPDATE below still touches `plan` (bumps
        // updated_at) even when note is the ONLY field set, same as a
        // links-only update already does.
        if (update.note)
        {
            if (auto r = record_edit_history(
                    db, "plan", plan_id, "note", "", update.edited_by, *update.note, update.note_kind, update.note_title);
                !r)
            {
                return std::unexpected(r.error());
            }
        }

        // Supersession is a pointer, not a label: naming a successor forces
        // the status, and claiming the status requires naming a successor.
        std::optional<std::string> status = update.status;
        if (update.superseded_by)
        {
            if (*update.superseded_by == plan_id)
            {
                return std::unexpected(Error{.code = 0, .message = "a plan cannot supersede itself"});
            }
            auto successor = row_exists(db, "SELECT 1 FROM plan WHERE plan_id = ?", *update.superseded_by);
            if (!successor)
            {
                return std::unexpected(successor.error());
            }
            if (!*successor)
            {
                return std::unexpected(Error{
                    .code = 0, .message = "superseded_by: no plan with id `" + *update.superseded_by + "`"});
            }
            if (status && *status != "superseded")
            {
                return std::unexpected(Error{
                    .code = 0,
                    .message = "superseded_by names a successor but status says '" + *status + "' — a superseded plan's status is 'superseded'"});
            }
            status = "superseded";
        }
        else if (status && *status == "superseded")
        {
            return std::unexpected(Error{
                .code = 0,
                .message = "status 'superseded' requires superseded_by naming the successor plan — if there is no successor, "
                           "the status you want is 'abandoned'"});
        }

        // A shipped plan with unruled questions is
        // a lie — `done` is refused while open questions remain; answer
        // or withdraw them first. The refusal lists them.
        if (status && *status == "done")
        {
            auto blockers = open_question_titles(db, plan_id);
            if (!blockers)
            {
                return std::unexpected(blockers.error());
            }
            if (!blockers->empty())
            {
                return std::unexpected(Error{
                    .code = 0,
                    .message = "a plan doesn't close with open questions — answer or withdraw them first: " + *blockers});
            }
        }

        // goal binding — empty string unbinds (descope), an id
        // binds after validation.
        if (update.goal_id && !update.goal_id->empty())
        {
            auto goal_exists = row_exists(db, "SELECT 1 FROM goal WHERE goal_id = ?", *update.goal_id);
            if (!goal_exists)
            {
                return std::unexpected(goal_exists.error());
            }
            if (!*goal_exists)
            {
                return std::unexpected(Error{.code = 0, .message = "goal_id: no goal with id `" + *update.goal_id + "`"});
            }
            // A frozen release takes no NEW member.
            auto current_goal = read_current_value(db, "SELECT COALESCE(goal_id, '') FROM plan WHERE plan_id = ?", plan_id);
            if (!current_goal)
            {
                return std::unexpected(current_goal.error());
            }
            if (auto r = check_goal_accepts_member(db, *update.goal_id, *current_goal); !r)
            {
                return std::unexpected(r.error());
            }
        }
        // Dropping a plan from its goal extends the SAME work_edit_history
        // mechanism title/summary/doc_path already use, not a special-
        // cased note+auto-decision path — every past rebinding becomes a
        // queryable trail (not just the most recent drop) for free, same
        // as those three fields. Recorded for EVERY goal_id change (bind,
        // rebind, and clear alike), same "any change is worth a history
        // row" reading those fields already get — not narrowed to only
        // the unbind-to-empty case.
        if (update.goal_id)
        {
            auto old_goal_id = read_current_value(db, "SELECT COALESCE(goal_id, '') FROM plan WHERE plan_id = ?", plan_id);
            if (!old_goal_id)
            {
                return std::unexpected(old_goal_id.error());
            }
            if (auto r = record_edit_history(
                    db, "plan", plan_id, "goal_id", *old_goal_id, update.edited_by,
                    update.goal_reason ? std::optional<std::string_view>(*update.goal_reason) : std::nullopt);
                !r)
            {
                return std::unexpected(r.error());
            }
        }
        // This plan's own default stage — validated against
        // the goal THIS update leaves it resolving to (its new goal_id
        // above if this same call rebinds it, else its current one).
        if (update.stage_id && !update.stage_id->empty())
        {
            std::string effective_goal_id = update.goal_id.value_or(std::string{});
            if (!update.goal_id)
            {
                auto current_goal = read_current_value(db, "SELECT COALESCE(goal_id, '') FROM plan WHERE plan_id = ?", plan_id);
                if (!current_goal)
                {
                    return std::unexpected(current_goal.error());
                }
                effective_goal_id = *current_goal;
            }
            if (auto r = validate_stage_in_goal(db, *update.stage_id, effective_goal_id); !r)
            {
                return std::unexpected(r.error());
            }
            // A passed stage takes no new plan (re-
            // stating the plan's own stage binds nothing new).
            auto current_stage = read_current_value(db, "SELECT COALESCE(stage_id, '') FROM plan WHERE plan_id = ?", plan_id);
            if (!current_stage)
            {
                return std::unexpected(current_stage.error());
            }
            if (*current_stage != *update.stage_id)
            {
                if (auto r = check_stage_accepts_binding(db, *update.stage_id); !r)
                {
                    return std::unexpected(r.error());
                }
            }
        }

        // Status changes earn the
        // same edit-history trail title/summary/doc_path/goal_id already
        // get — "who/when last changed this plan's status" is exactly what
        // the dashboard's own control needs to show, and had nothing to read
        // before this. Recorded after every validation above has already
        // passed (self-supersede, missing successor, done-with-open-
        // questions) so a REJECTED request never leaves a phantom history
        // row behind — same ordering discipline as everything else in this
        // function, just placed at the end since `status` here is the
        // fully-resolved value (supersession may have forced it above).
        if (status)
        {
            auto old_status = read_current_value(db, "SELECT status FROM plan WHERE plan_id = ?", plan_id);
            if (!old_status)
            {
                return std::unexpected(old_status.error());
            }
            if (auto r = record_edit_history(db, "plan", plan_id, "status", *old_status, update.edited_by); !r)
            {
                return std::unexpected(r.error());
            }
        }

        std::string sql = "UPDATE plan SET updated_at = {NOW}";
        if (status)
        {
            sql += ", status = ?";
        }
        if (update.superseded_by)
        {
            sql += ", superseded_by = ?";
        }
        if (update.goal_id)
        {
            sql += update.goal_id->empty() ? ", goal_id = NULL" : ", goal_id = ?";
        }
        if (update.stage_id)
        {
            sql += update.stage_id->empty() ? ", stage_id = NULL" : ", stage_id = ?";
        }
        if (update.importance)
        {
            sql += ", importance = ?";
        }
        if (update.title)
        {
            sql += ", title = ?";
        }
        if (update.summary)
        {
            sql += ", summary = ?";
        }
        if (update.doc_path)
        {
            sql += ", doc_path = ?";
        }
        sql += " WHERE plan_id = ?";

        auto stmt = Statement::create(db, sql);
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        int bind_index = 1;
        if (status)
        {
            if (auto r = stmt->bind(bind_index++, *status); !r)
            {
                return std::unexpected(r.error());
            }
        }
        if (update.superseded_by)
        {
            if (auto r = stmt->bind(bind_index++, *update.superseded_by); !r)
            {
                return std::unexpected(r.error());
            }
        }
        if (update.goal_id && !update.goal_id->empty())
        {
            if (auto r = stmt->bind(bind_index++, *update.goal_id); !r)
            {
                return std::unexpected(r.error());
            }
        }
        if (update.stage_id && !update.stage_id->empty())
        {
            if (auto r = stmt->bind(bind_index++, *update.stage_id); !r)
            {
                return std::unexpected(r.error());
            }
        }
        if (update.importance)
        {
            if (auto r = stmt->bind(bind_index++, static_cast<std::int64_t>(*update.importance)); !r)
            {
                return std::unexpected(r.error());
            }
        }
        if (update.title)
        {
            if (auto r = stmt->bind(bind_index++, *update.title); !r)
            {
                return std::unexpected(r.error());
            }
        }
        if (update.summary)
        {
            if (auto r = stmt->bind(bind_index++, *update.summary); !r)
            {
                return std::unexpected(r.error());
            }
        }
        if (update.doc_path)
        {
            if (auto r = stmt->bind(bind_index++, *update.doc_path); !r)
            {
                return std::unexpected(r.error());
            }
        }
        if (auto r = stmt->bind(bind_index, plan_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = stmt->step(); !r)
        {
            return std::unexpected(r.error());
        }

        if (auto r = insert_work_links(db, "plan", plan_id, update.links); !r)
        {
            return r;
        }

        // Keep work_fts in sync (title/summary — doc_path never
        // rode the FTS row) using the row's current post-write values, the
        // same reasoning as update_task's own sync just above.
        if (update.title || update.summary)
        {
            auto current = Statement::create(db, "SELECT title, COALESCE(summary, '') FROM plan WHERE plan_id = ?");
            if (!current)
            {
                return std::unexpected(current.error());
            }
            if (auto r = current->bind(1, plan_id); !r)
            {
                return std::unexpected(r.error());
            }
            auto row = current->step();
            if (!row)
            {
                return std::unexpected(row.error());
            }
            if (*row)
            {
                if (auto r = update_work_fts(db, "plan", plan_id, current->column_text(0), current->column_text(1)); !r)
                {
                    return std::unexpected(r.error());
                }
            }
        }

        if (auto r = transaction->commit(); !r)
        {
            return std::unexpected(r.error());
        }
        return {};
    }

    std::expected<bool, Error> plan_has_open_questions(Database& db, std::string_view plan_id)
    {
        return row_exists(db, "SELECT 1 FROM question WHERE plan_id = ? AND status = 'open'", plan_id);
    }

    std::expected<std::optional<std::string>, Error> resolve_work_id(Database& db, std::string_view id)
    {
        auto stmt = Statement::create(
            db,
            "SELECT 'plan' FROM plan WHERE plan_id = ?1 UNION ALL SELECT 'task' FROM task WHERE task_id = ?1 "
            "UNION ALL SELECT 'question' FROM question WHERE question_id = ?1 "
            "UNION ALL SELECT 'goal' FROM goal WHERE goal_id = ?1 "
            "UNION ALL SELECT 'stage' FROM goal_stage WHERE stage_id = ?1 LIMIT 1");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = stmt->bind(1, id); !r)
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

    std::expected<WorkIdPrefixResolution, Error> resolve_work_id_prefix(
        Database& db, std::string_view prefix, std::optional<std::int64_t> workspace_id)
    {
        WorkIdPrefixResolution out;
        const auto is_hex = [](char c) { return std::isxdigit(static_cast<unsigned char>(c)) != 0; };
        if (prefix.size() < 8 || !std::ranges::all_of(prefix, is_hex))
        {
            return out;
        }
        std::string lowered(prefix);
        std::ranges::transform(lowered, lowered.begin(), [](char c) { return static_cast<char>(std::tolower(static_cast<unsigned char>(c))); });

        // ?1 is hex-validated above, so it is safe inside GLOB (no wildcard
        // characters); ?2 NULL = every workspace. Fetch one more than the cap
        // so "more than the cap" is still seen as ambiguous.
        auto stmt = Statement::create(
            db,
            "SELECT kind, id FROM ("
            "SELECT 'plan' AS kind, plan_id AS id FROM plan WHERE plan_id GLOB ?1 || '*' AND (?2 IS NULL OR workspace_id = ?2) "
            "UNION ALL SELECT 'task', task_id FROM task WHERE task_id GLOB ?1 || '*' AND (?2 IS NULL OR workspace_id = ?2) "
            "UNION ALL SELECT 'question', question_id FROM question WHERE question_id GLOB ?1 || '*' AND (?2 IS NULL OR workspace_id = ?2) "
            "UNION ALL SELECT 'goal', goal_id FROM goal WHERE goal_id GLOB ?1 || '*' AND (?2 IS NULL OR workspace_id = ?2)"
            ") ORDER BY id LIMIT ?3");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = stmt->bind(1, std::string_view(lowered)); !r)
        {
            return std::unexpected(r.error());
        }
        if (workspace_id)
        {
            if (auto r = stmt->bind(2, *workspace_id); !r)
            {
                return std::unexpected(r.error());
            }
        }
        else if (auto r = stmt->bind_null(2); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = stmt->bind(3, static_cast<std::int64_t>(kWorkIdPrefixCandidateCap)); !r)
        {
            return std::unexpected(r.error());
        }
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
            out.candidates.push_back(WorkIdPrefixHit{.kind = stmt->column_text(0), .id = stmt->column_text(1)});
        }
        if (out.candidates.size() == 1)
        {
            out.match = out.candidates.front();
        }
        return out;
    }

    std::expected<std::vector<BacklinkRow>, Error> list_backlinks(Database& db, std::string_view target_kind, std::string_view target_id)
    {
        // work_link's owner is plan/task/question, plus
        // 'session' — one UNION ALL per owner kind, joined
        // straight to its title/status/plan_id, ?1/?2 reused across all
        // four the same way resolve_work_id reuses its own numbered
        // parameter. A session has no plan_id of its own — '' (empty),
        // same "not applicable" convention plan's own branch already uses.
        auto stmt = Statement::create(
            db,
            "SELECT 'plan', p.plan_id, p.title, p.status, '', wl.relation "
            "FROM work_link wl JOIN plan p ON p.plan_id = wl.owner_id "
            "WHERE wl.owner_kind = 'plan' AND wl.target_kind = ?1 AND wl.target_id = ?2 "
            "UNION ALL "
            "SELECT 'task', t.task_id, t.title, t.status, COALESCE(t.plan_id, ''), wl.relation "
            "FROM work_link wl JOIN task t ON t.task_id = wl.owner_id "
            "WHERE wl.owner_kind = 'task' AND wl.target_kind = ?1 AND wl.target_id = ?2 "
            "UNION ALL "
            "SELECT 'question', q.question_id, q.title, q.status, COALESCE(q.plan_id, ''), wl.relation "
            "FROM work_link wl JOIN question q ON q.question_id = wl.owner_id "
            "WHERE wl.owner_kind = 'question' AND wl.target_kind = ?1 AND wl.target_id = ?2 "
            "UNION ALL "
            "SELECT 'session', s.session_id, COALESCE(s.title, ''), s.status, '', wl.relation "
            "FROM work_link wl JOIN agent_session s ON s.session_id = wl.owner_id "
            "WHERE wl.owner_kind = 'session' AND wl.target_kind = ?1 AND wl.target_id = ?2 "
            "ORDER BY 1, 2");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        // A symbol target also answers for every id a rename job carried to it
        // (symbol_id_predecessors; empty for a text that is not a symbol id), like list_tasks' target filter.
        std::vector<std::string> ids{std::string(target_id)};
        if (target_kind == "symbol")
        {
            auto predecessors = symbol_id_predecessors(db, target_id);
            if (!predecessors)
            {
                return std::unexpected(predecessors.error());
            }
            ids.insert(ids.end(), predecessors->begin(), predecessors->end());
        }
        std::vector<BacklinkRow> out;
        for (const auto& id : ids)
        {
            if (auto r = stmt->reset(); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = stmt->bind(1, target_kind); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = stmt->bind(2, std::string_view(id)); !r)
            {
                return std::unexpected(r.error());
            }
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
                out.push_back(BacklinkRow{
                    .owner_kind = stmt->column_text(0),
                    .owner_id = stmt->column_text(1),
                    .owner_title = stmt->column_text(2),
                    .owner_status = stmt->column_text(3),
                    .owner_plan_id = stmt->column_text(4),
                    .relation = stmt->column_text(5),
                });
            }
        }
        if (ids.size() > 1)
        {
            const auto key = [](const BacklinkRow& row) { return std::tie(row.owner_kind, row.owner_id, row.relation); };
            std::stable_sort(out.begin(), out.end(), [&key](const BacklinkRow& a, const BacklinkRow& b) { return key(a) < key(b); });
            out.erase(std::unique(out.begin(), out.end(), [&key](const BacklinkRow& a, const BacklinkRow& b) { return key(a) == key(b); }), out.end());
        }
        return out;
    }

    std::expected<std::vector<WorkLink>, Error> list_links(Database& db, std::string_view owner_kind, std::string_view owner_id)
    {
        return fetch_links(db, owner_kind, owner_id);
    }

    std::expected<std::unordered_map<std::string, std::int64_t>, Error> backlink_counts(
        Database& db, std::string_view target_kind)
    {
        auto stmt = Statement::create(
            db, "SELECT target_id, COUNT(*) FROM work_link WHERE target_kind = ? GROUP BY target_id");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = stmt->bind(1, target_kind); !r)
        {
            return std::unexpected(r.error());
        }
        std::unordered_map<std::string, std::int64_t> out;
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
            out.emplace(stmt->column_text(0), stmt->column_int64(1));
        }
        // A link to a symbol id a rename job carried counts for the current
        // symbol it was carried to (current_symbol_successor), the stored id's own count kept. Only stored ids that
        // are not current are followed: one indexed lookup each.
        if (target_kind == "symbol" && !out.empty())
        {
            auto is_current = Statement::create(db, "SELECT 1 FROM symbol_current WHERE symbol_id = ?1");
            if (!is_current)
            {
                return std::unexpected(is_current.error());
            }
            std::vector<std::pair<std::string, std::int64_t>> carried;
            for (const auto& [stored, count] : out)
            {
                if (auto r = is_current->reset(); !r)
                {
                    return std::unexpected(r.error());
                }
                if (auto r = is_current->bind(1, std::string_view(stored)); !r)
                {
                    return std::unexpected(r.error());
                }
                auto row = is_current->step();
                if (!row)
                {
                    return std::unexpected(row.error());
                }
                if (*row)
                {
                    continue;
                }
                auto successor = current_symbol_successor(db, stored);
                if (!successor)
                {
                    return std::unexpected(successor.error());
                }
                if (*successor && **successor != stored)
                {
                    carried.emplace_back(**successor, count);
                }
            }
            for (const auto& [current, count] : carried)
            {
                out[current] += count;
            }
        }
        return out;
    }

    std::expected<std::unordered_map<std::string, SessionAncestry>, Error> compute_session_ancestry(
        Database& db, const std::vector<std::string>& session_ids)
    {
        std::unordered_map<std::string, SessionAncestry> out;
        if (session_ids.empty())
        {
            return out; // "IN ()"/empty VALUES is invalid SQLite syntax -- short-circuit like
                        // list_agent_sessions_for_workspaces does for an empty workspace_ids.
        }

        // De-duplicated seed list: one base row per DISTINCT id (a
        // duplicate would just be wasted VALUES rows -- the recursion
        // itself is unaffected either way since orig_id keys the output).
        std::vector<std::string> ids;
        {
            std::unordered_set<std::string> seen;
            ids.reserve(session_ids.size());
            for (const auto& id : session_ids)
            {
                if (seen.insert(id).second)
                {
                    ids.push_back(id);
                }
            }
        }

        // Base case: each requested id starts as its own root candidate
        // (depth 0, root = self). Recursive step: walk UP via the
        // spawned_by link whose target is the CURRENT node (target_id =
        // a.cur_id) to that link's owner_id (the parent) — see this
        // function's own header comment for why owner=parent here. `path`
        // is a comma-fenced string of every id visited on THIS branch;
        // the WHERE guard on the recursive term refuses to step to a
        // parent id already in that path, which is what makes a corrupt
        // spawned_by cycle terminate instead of recursing forever. The
        // final SELECT keeps, per orig_id, only the row(s) at that id's
        // own maximum depth reached -- either a genuine root (no further
        // parent exists) or the point a cycle guard stopped the walk.
        // `v.column1` (not an `AS v(id)` column-alias list on the derived
        // table) — this build's SQLite parser rejects a table-alias
        // column-rename list on ANY subquery/VALUES-clause table (it fails
        // with SQLITE_ERROR at prepare time even for a trivial
        // `SELECT v.id FROM (VALUES (1)) AS v(id)` or a plain `(SELECT 1 AS
        // a) AS x(a)`, despite that syntax being documented upstream) —
        // `column1` is SQLite's own implicit name for a VALUES clause's
        // first (and here, only) column, no alias list needed.
        //
        // The final per-orig_id "keep only the max-depth row(s)" step used to be a
        // correlated `NOT EXISTS (SELECT 1 FROM ancestry a2 WHERE
        // a2.orig_id = a.orig_id AND a2.depth > a.depth)`, i.e. a self-join
        // of the CTE's own output against itself. Profiling that shape in
        // isolation (work_store_test.cpp's own EXPLAIN-QUERY-PLAN-plus-
        // timing test just above this function's own callers below) shows
        // this SQLite build (3.53)
        // already plans it as `MATERIALIZE ancestry` + an AUTOMATIC
        // COVERING INDEX with a Bloom filter over the materialised CTE —
        // effectively O(n log n), not the naive O(n^2) the query's own
        // *shape* suggests reading it cold (5,000 ids, no parents: ~48ms in
        // that isolated test, nowhere near the dominant cost in the real
        // route's own ~540ms total — see AgentSessionJson.cpp's own
        // batch_repo_summaries comment, which independently profiled the
        // per-row JSON object build as the actual dominant remaining cost).
        // Replaced anyway with an equivalent `ROW_NUMBER() OVER (PARTITION
        // BY orig_id ORDER BY depth DESC)` pick-the-max (no per-row correlated
        // NOT EXISTS): this doesn't depend
        // on the query planner's automatic-index heuristic kicking in (which
        // is a cost-based choice, not a guarantee, and could in principle
        // skip the temp index on a build/pragma where automatic_index is
        // off or the planner judges it not worth it) — a window function
        // sorts once and is O(n log n) by construction, with no self-join
        // in the SQL text at all. Same "last row wins" tie-break semantics
        // for a corrupt multi-parent case (ORDER BY depth DESC alone is not
        // a full tie-break — SQLite picks an arbitrary row among ties, same
        // as the old NOT EXISTS's "last row wins" comment below already
        // documented); the genuine single-max-per-orig_id case (everything
        // that isn't a corrupt loop) is unaffected.
        std::string sql =
            "WITH RECURSIVE ancestry(orig_id, cur_id, depth, path) AS ("
            "  SELECT v.column1, v.column1, 0, ',' || v.column1 || ',' FROM (VALUES ";
        for (std::size_t i = 0; i < ids.size(); ++i)
        {
            sql += (i == 0) ? "(?)" : ", (?)";
        }
        sql +=
            ") AS v"
            "  UNION ALL"
            "  SELECT a.orig_id, wl.owner_id, a.depth + 1, a.path || wl.owner_id || ','"
            "  FROM ancestry a"
            "  JOIN work_link wl ON wl.owner_kind = 'session' AND wl.target_kind = 'session' "
            "AND wl.relation = 'spawned_by' AND wl.target_id = a.cur_id"
            "  WHERE {POSITION(a.path, ',' || wl.owner_id || ',')} = 0"
            ") "
            "SELECT orig_id, cur_id, depth FROM ("
            "  SELECT a.orig_id AS orig_id, a.cur_id AS cur_id, a.depth AS depth, "
            "ROW_NUMBER() OVER (PARTITION BY a.orig_id ORDER BY a.depth DESC) AS rn FROM ancestry a"
            ") WHERE rn = 1";

        auto stmt = Statement::create(db, sql);
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        for (std::size_t i = 0; i < ids.size(); ++i)
        {
            if (auto r = stmt->bind(static_cast<int>(i + 1), ids[i]); !r)
            {
                return std::unexpected(r.error());
            }
        }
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
            // A corrupt multi-parent input (two different owners both
            // claiming the same target_id) can tie two branches at the
            // same max depth for one orig_id -- last row wins, an
            // arbitrary but still-terminating answer, not a hang.
            out[stmt->column_text(0)] =
                SessionAncestry{.depth = static_cast<int>(stmt->column_int64(2)), .root_session_id = stmt->column_text(1)};
        }
        return out;
    }

    std::expected<std::vector<std::string>, Error> list_session_descendant_ids(Database& db, std::string_view session_id)
    {
        // Downward mirror of compute_session_ancestry's walk: starts at
        // `session_id` (depth irrelevant here, only reachability matters)
        // and follows spawned_by the other way -- from a node's own
        // owner_id (parent) to every target_id (child) it owns -- with the
        // identical in-path cycle guard.
        auto stmt = Statement::create(
            db,
            "WITH RECURSIVE descendants(id, path) AS ("
            "  SELECT ?1, ',' || ?1 || ','"
            "  UNION ALL"
            "  SELECT wl.target_id, d.path || wl.target_id || ','"
            "  FROM descendants d"
            "  JOIN work_link wl ON wl.owner_kind = 'session' AND wl.target_kind = 'session' "
            "AND wl.relation = 'spawned_by' AND wl.owner_id = d.id"
            "  WHERE {POSITION(d.path, ',' || wl.target_id || ',')} = 0"
            ") "
            "SELECT id FROM descendants WHERE id != ?1");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = stmt->bind(1, session_id); !r)
        {
            return std::unexpected(r.error());
        }
        std::vector<std::string> out;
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
            out.push_back(stmt->column_text(0));
        }
        return out;
    }

    std::expected<std::vector<std::string>, Error> list_session_descendant_ids_deepest_first(Database& db, std::string_view session_id)
    {
        // See this function's own header comment (WorkStore.hpp) for the
        // "sort the flat set by absolute depth" ordering proof. Composes
        // list_session_descendant_ids (subtree membership) with
        // compute_session_ancestry (each member's own absolute depth) —
        // two queries, not a third bespoke recursive CTE, deliberately:
        // both primitives are already independently tested, so this
        // has nothing new to get wrong beyond the sort itself.
        auto descendant_ids = list_session_descendant_ids(db, session_id);
        if (!descendant_ids)
        {
            return std::unexpected(std::move(descendant_ids).error());
        }
        if (descendant_ids->empty())
        {
            return std::vector<std::string>{};
        }
        auto ancestry = compute_session_ancestry(db, *descendant_ids);
        if (!ancestry)
        {
            return std::unexpected(std::move(ancestry).error());
        }
        std::vector<std::string> ordered = std::move(*descendant_ids);
        std::stable_sort(ordered.begin(), ordered.end(), [&ancestry](const std::string& a, const std::string& b) {
            const int depth_a = ancestry->contains(a) ? ancestry->at(a).depth : 0;
            const int depth_b = ancestry->contains(b) ? ancestry->at(b).depth : 0;
            return depth_a > depth_b;
        });
        return ordered;
    }

    std::expected<std::vector<PlanOverview>, Error> list_plans(
        Database& db, std::int64_t workspace_id, std::string_view status, std::string_view goal_id)
    {
        std::string sql = std::string(kPlanOverviewSelect) + "WHERE p.workspace_id = ?";
        if (!status.empty())
        {
            sql += " AND p.status = ?";
        }
        if (!goal_id.empty())
        {
            sql += " AND p.goal_id = ?";
        }
        sql += " ORDER BY p.updated_at DESC, p.plan_id";

        auto stmt = Statement::create(db, sql);
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        int bind_index = 1;
        if (auto r = stmt->bind(bind_index++, workspace_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (!status.empty())
        {
            if (auto r = stmt->bind(bind_index++, status); !r)
            {
                return std::unexpected(r.error());
            }
        }
        if (!goal_id.empty())
        {
            if (auto r = stmt->bind(bind_index++, goal_id); !r)
            {
                return std::unexpected(r.error());
            }
        }

        std::vector<PlanOverview> out;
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
            out.push_back(read_plan_overview(*stmt));
        }
        if (auto attached = attach_links_and_history(db, "plan", out, [](const PlanOverview& plan) -> const std::string& { return plan.plan_id; });
            !attached)
        {
            return std::unexpected(attached.error());
        }
        return out;
    }

    std::expected<std::vector<PlanOverview>, Error> list_plans_for_workspaces(
        Database& db, const std::optional<std::vector<std::int64_t>>& workspace_ids, std::string_view status)
    {
        // A principal with zero memberships is a real, valid caller (not
        // an error) — "IN ()" is invalid SQLite syntax, so this is the one
        // case worth short-circuiting before ever building a statement.
        if (workspace_ids && workspace_ids->empty())
        {
            return std::vector<PlanOverview>{};
        }

        std::string sql = std::string(kPlanOverviewSelect) + "WHERE 1 = 1";
        if (workspace_ids)
        {
            sql += " AND p.workspace_id IN (";
            for (std::size_t i = 0; i < workspace_ids->size(); ++i)
            {
                sql += (i == 0) ? "?" : ", ?";
            }
            sql += ")";
        }
        if (!status.empty())
        {
            sql += " AND p.status = ?";
        }
        sql += " ORDER BY p.updated_at DESC, p.plan_id";

        auto stmt = Statement::create(db, sql);
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        int index = 1;
        if (workspace_ids)
        {
            for (const auto workspace_id : *workspace_ids)
            {
                if (auto r = stmt->bind(index++, workspace_id); !r)
                {
                    return std::unexpected(r.error());
                }
            }
        }
        if (!status.empty())
        {
            if (auto r = stmt->bind(index++, status); !r)
            {
                return std::unexpected(r.error());
            }
        }

        std::vector<PlanOverview> out;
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
            out.push_back(read_plan_overview(*stmt));
        }
        if (auto attached = attach_links_and_history(db, "plan", out, [](const PlanOverview& plan) -> const std::string& { return plan.plan_id; });
            !attached)
        {
            return std::unexpected(attached.error());
        }
        return out;
    }

    std::expected<std::vector<TaskOverview>, Error> list_tasks(Database& db, std::int64_t workspace_id, const TaskFilter& filter)
    {
        // The target filter is an EXISTS over work_link, not a JOIN: a task
        // may reach the same target through several links, and a JOIN
        // would need SELECT DISTINCT -- which Postgres refuses next to this
        // ORDER BY (42P10: its expressions are not in the select list).
        std::string sql =
            "SELECT t.task_id, COALESCE(t.plan_id, ''), t.title, COALESCE(t.body, ''), t.status, t.priority, "
            "t.ordinal, COALESCE(t.created_at, ''), COALESCE(t.updated_at, ''), COALESCE(t.closed_at, ''), "
            "COALESCE(t.close_note, ''), t.workspace_id, t.repo_id, t.author_id, COALESCE(t.goal_id, ''), "
            "COALESCE(t.stage_id, ''), COALESCE(t.preferred_variant, ''), "
            "COALESCE((SELECT oc.name FROM org_chart oc WHERE oc.chart_id = t.org_chart_id), '') FROM task t";
        // Statement only exposes positional binds, so the optional
        // filters use fixed ?N numbers — a number absent from the SQL is
        // simply never bound.
        if (filter.goal_id)
        {
            // A task's own goal_id override wins if set,
            // else it inherits its plan's — the same resolution
            // compute_goal_contributions already does by hand, done here
            // in SQL instead so the filter and the SELECT stay one
            // query. LEFT JOIN because a parentless todo has no plan row
            // to inherit from at all (gp.goal_id reads NULL then, which
            // simply never matches a real goal id).
            sql += " LEFT JOIN plan gp ON gp.plan_id = t.plan_id";
        }
        sql += " WHERE t.workspace_id = ?1";
        // The symbol ids a rename job carried to the queried id (rename_map
        // kind symbol_id) match too, bound from ?7 on; the link rows are never rewritten.
        std::vector<std::string> carried_from;
        if (filter.target_id)
        {
            auto predecessors = symbol_id_predecessors(db, *filter.target_id);
            if (!predecessors)
            {
                return std::unexpected(predecessors.error());
            }
            carried_from = std::move(*predecessors);
        }
        if (filter.target_id)
        {
            // Exact match OR the stored target is a glob the queried id
            // satisfies — memory_link's file-path convention, so "which
            // tasks touch src/kaarne/Mcp/Server.cpp" finds a task linked
            // to "src/kaarne/Mcp/*".
            sql += " AND EXISTS (SELECT 1 FROM work_link wl WHERE wl.owner_kind = 'task' AND wl.owner_id = t.task_id "
                   "AND (wl.target_id = ?2 OR ?2 GLOB wl.target_id";
            if (!carried_from.empty())
            {
                sql += " OR wl.target_id IN (";
                for (std::size_t i = 0; i < carried_from.size(); ++i)
                {
                    sql += (i == 0 ? "?" : ", ?") + std::to_string(7 + i);
                }
                sql += ")";
            }
            sql += ")";
            if (filter.target_kind)
            {
                sql += " AND wl.target_kind = ?5";
            }
            sql += ")";
        }
        if (filter.plan_id)
        {
            sql += " AND t.plan_id = ?3";
        }
        else if (filter.parentless)
        {
            sql += " AND t.plan_id IS NULL";
        }
        if (filter.status)
        {
            sql += " AND t.status = ?4";
        }
        if (filter.goal_id)
        {
            sql += " AND COALESCE(NULLIF(t.goal_id, ''), gp.goal_id) = ?6";
        }
        // One row by primary key (get_task). Its bind number follows the carried symbol ids so
        // it can never collide with ?7+.
        const int task_id_bind = static_cast<int>(7 + carried_from.size());
        if (filter.task_id)
        {
            sql += " AND t.task_id = ?" + std::to_string(task_id_bind);
        }
        // A plan's board reads in step order; every other view reads
        // open-first, then oldest-first (the standing queue intuition).
        sql += filter.plan_id
                   ? " ORDER BY t.ordinal, t.task_id"
                   : " ORDER BY CASE WHEN t.status IN ('pending','in_progress','blocked') THEN 0 ELSE 1 END, "
                     "t.created_at, t.task_id";

        auto stmt = Statement::create(db, sql);
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = stmt->bind(1, workspace_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (filter.target_id)
        {
            if (auto r = stmt->bind(2, *filter.target_id); !r)
            {
                return std::unexpected(r.error());
            }
        }
        if (filter.plan_id)
        {
            if (auto r = stmt->bind(3, *filter.plan_id); !r)
            {
                return std::unexpected(r.error());
            }
        }
        if (filter.status)
        {
            if (auto r = stmt->bind(4, *filter.status); !r)
            {
                return std::unexpected(r.error());
            }
        }
        if (filter.target_id && filter.target_kind)
        {
            if (auto r = stmt->bind(5, *filter.target_kind); !r)
            {
                return std::unexpected(r.error());
            }
        }
        if (filter.goal_id)
        {
            if (auto r = stmt->bind(6, *filter.goal_id); !r)
            {
                return std::unexpected(r.error());
            }
        }
        for (std::size_t i = 0; i < carried_from.size(); ++i)
        {
            if (auto r = stmt->bind(static_cast<int>(7 + i), std::string_view(carried_from[i])); !r)
            {
                return std::unexpected(r.error());
            }
        }
        if (filter.task_id)
        {
            if (auto r = stmt->bind(task_id_bind, *filter.task_id); !r)
            {
                return std::unexpected(r.error());
            }
        }

        std::vector<TaskOverview> out;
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
            TaskOverview task{
                .task_id = stmt->column_text(0),
                .plan_id = stmt->column_text(1),
                .title = stmt->column_text(2),
                .body = stmt->column_text(3),
                .status = stmt->column_text(4),
                .priority = static_cast<int>(stmt->column_int64(5)),
                .ordinal = std::nullopt,
                .created_at = stmt->column_text(7),
                .updated_at = stmt->column_text(8),
                .closed_at = stmt->column_text(9),
                .close_note = stmt->column_text(10),
                .workspace_id = stmt->column_int64(11),
                .repo_id = std::nullopt,
                .author_id = std::nullopt,
                .links = {},
                .goal_id = stmt->column_text(14),
                .stage_id = stmt->column_text(15),
                .edit_history = {},
                .preferred_variant = stmt->column_text(16),
                .organisation = stmt->column_text(17),
            };
            if (!stmt->column_is_null(6))
            {
                task.ordinal = stmt->column_int64(6);
            }
            if (!stmt->column_is_null(12))
            {
                task.repo_id = stmt->column_int64(12);
            }
            if (!stmt->column_is_null(13))
            {
                task.author_id = stmt->column_int64(13);
            }
            out.push_back(std::move(task));
        }

        // DISPATCH-MUTEX-7S: links + edit trail for every row in two batched
        // reads (attach_links_and_history), then the note-preview clip below.
        if (auto attached = attach_links_and_history(db, "task", out, [](const TaskOverview& task) -> const std::string& { return task.task_id; });
            !attached)
        {
            return std::unexpected(attached.error());
        }
        for (auto& task : out)
        {
            // A task's notes-log rows
            // DO appear in its edit history (interleaved with the field
            // edits by timestamp, author = edited_by), but only as a
            // PREVIEW -- the first kNotePreviewChars characters of the
            // note, carried in `reason` -- so a task row never drags every
            // full note body along. The full text still reads through
            // list_edit_history_field (the notes log).
            for (auto& entry : task.edit_history)
            {
                if (entry.field_name == kNoteField && entry.reason)
                {
                    entry.reason = note_preview(*entry.reason);
                }
            }
        }
        return out;
    }

    std::expected<WorkLabels, Error> list_work_labels(Database& db, std::int64_t workspace_id)
    {
        WorkLabels out;
        {
            auto stmt = Statement::create(
                db,
                "SELECT plan_id, title, COALESCE(goal_id, ''), COALESCE(stage_id, '') FROM plan WHERE workspace_id = ?");
            if (!stmt)
            {
                return std::unexpected(stmt.error());
            }
            if (auto r = stmt->bind(1, workspace_id); !r)
            {
                return std::unexpected(r.error());
            }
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
                out.plans.push_back(WorkPlanLabel{
                    .plan_id = stmt->column_text(0),
                    .title = stmt->column_text(1),
                    .goal_id = stmt->column_text(2),
                    .stage_id = stmt->column_text(3),
                });
            }
        }
        {
            auto stmt = Statement::create(
                db, "SELECT task_id, title, COALESCE(plan_id, '') FROM task WHERE workspace_id = ?");
            if (!stmt)
            {
                return std::unexpected(stmt.error());
            }
            if (auto r = stmt->bind(1, workspace_id); !r)
            {
                return std::unexpected(r.error());
            }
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
                out.tasks.push_back(WorkTaskLabel{
                    .task_id = stmt->column_text(0),
                    .title = stmt->column_text(1),
                    .plan_id = stmt->column_text(2),
                });
            }
        }
        return out;
    }

    std::expected<std::optional<PlanDetail>, Error> get_plan(Database& db, std::string_view plan_id)
    {
        const std::string sql = std::string(kPlanOverviewSelect) + "WHERE p.plan_id = ?";
        auto stmt = Statement::create(db, sql);
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = stmt->bind(1, plan_id); !r)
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
            return std::optional<PlanDetail>{};
        }

        PlanDetail detail{.plan = read_plan_overview(*stmt), .links = {}, .tasks = {}};

        auto links = fetch_links(db, "plan", plan_id);
        if (!links)
        {
            return std::unexpected(links.error());
        }
        detail.links = std::move(*links);

        // The edit trail — read_plan_overview doesn't populate it
        // (it has no db handle to query with), same reason it leaves
        // `links` for the caller too.
        auto edit_history = list_edit_history(db, "plan", plan_id);
        if (!edit_history)
        {
            return std::unexpected(edit_history.error());
        }
        detail.plan.edit_history = std::move(*edit_history);

        // The workspace is implied by the plan — the overview row already
        // carries it.
        auto tasks = list_tasks(db, detail.plan.workspace_id, TaskFilter{.plan_id = std::string(plan_id)});
        if (!tasks)
        {
            return std::unexpected(tasks.error());
        }
        detail.tasks = std::move(*tasks);
        auto questions = list_questions(
            db, detail.plan.workspace_id, QuestionFilter{.plan_id = std::string(plan_id), .status = std::nullopt});
        if (!questions)
        {
            return std::unexpected(questions.error());
        }
        detail.questions = std::move(*questions);
        return std::optional<PlanDetail>{std::move(detail)};
    }

    // The plan row and its task counts, nothing else -- no links,
    // no edit trail, no tasks, no questions (get_plan loads every task and question of the plan, so its
    // rows grow with the plan). One statement; the counts are COUNT/SUM over this one plan's tasks.
    std::expected<std::optional<PlanOverview>, Error> get_plan_overview(Database& db, std::string_view plan_id)
    {
        const std::string sql = std::string(kPlanOverviewColumns) + "FROM plan p LEFT JOIN (SELECT plan_id, " + kPlanTaskCounts +
            "FROM task WHERE plan_id = ? GROUP BY plan_id) t ON t.plan_id = p.plan_id WHERE p.plan_id = ?";
        auto stmt = Statement::create(db, sql);
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = stmt->bind(1, plan_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = stmt->bind(2, plan_id); !r)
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
            return std::optional<PlanOverview>{};
        }
        return std::optional<PlanOverview>{read_plan_overview(*stmt)};
    }

    std::expected<std::optional<std::string>, Error> resolve_plan_ref(Database& db, std::string_view id_or_ordinal)
    {
        {
            auto by_id = Statement::create(db, "SELECT plan_id FROM plan WHERE plan_id = ?");
            if (!by_id)
            {
                return std::unexpected(by_id.error());
            }
            if (auto r = by_id->bind(1, id_or_ordinal); !r)
            {
                return std::unexpected(r.error());
            }
            auto row = by_id->step();
            if (!row)
            {
                return std::unexpected(row.error());
            }
            if (*row)
            {
                return by_id->column_text(0);
            }
        }

        // Not a real id — try it as an ordinal prefix. The three LIKE
        // metacharacters escaped so a literal %/_ in the input (unlikely
        // for a doc ordinal, but not this function's job to assume)
        // matches itself rather than acting as a wildcard — same
        // discipline as RepoStore.cpp's own file-path LIKE filter.
        std::string pattern;
        for (const char c : id_or_ordinal)
        {
            if (c == '%' || c == '_' || c == '\\')
            {
                pattern.push_back('\\');
            }
            pattern.push_back(c);
        }
        pattern += " %";

        auto by_ordinal = Statement::create(db, "SELECT plan_id FROM plan WHERE title LIKE ? ESCAPE '\\'");
        if (!by_ordinal)
        {
            return std::unexpected(by_ordinal.error());
        }
        if (auto r = by_ordinal->bind(1, pattern); !r)
        {
            return std::unexpected(r.error());
        }
        std::vector<std::string> matches;
        while (true)
        {
            auto row = by_ordinal->step();
            if (!row)
            {
                return std::unexpected(row.error());
            }
            if (!*row)
            {
                break;
            }
            matches.push_back(by_ordinal->column_text(0));
            if (matches.size() > 1)
            {
                break; // ambiguous already proven — no need to keep scanning
            }
        }
        if (matches.empty())
        {
            return std::optional<std::string>{};
        }
        if (matches.size() > 1)
        {
            return std::unexpected(Error{
                .code = 0,
                .message = "resolve_plan_ref: \"" + std::string(id_or_ordinal) + "\" matches more than one plan's title — pass the full plan id instead",
            });
        }
        return matches.front();
    }

    std::expected<std::optional<TaskOverview>, Error> get_task(Database& db, std::string_view task_id)
    {
        // One row by id: resolve the workspace off the row itself, then
        // reuse list_tasks so the row shape (and its links) can never
        // drift from the list queries'.
        auto scope = Statement::create(db, "SELECT workspace_id, plan_id FROM task WHERE task_id = ?");
        if (!scope)
        {
            return std::unexpected(scope.error());
        }
        if (auto r = scope->bind(1, task_id); !r)
        {
            return std::unexpected(r.error());
        }
        auto row = scope->step();
        if (!row)
        {
            return std::unexpected(row.error());
        }
        if (!*row)
        {
            return std::optional<TaskOverview>{};
        }
        // The same row-building code as the list, narrowed to this one id in SQL (and so its
        // links / edit trail batches read one owner), instead of listing the whole workspace and keeping one row.
        auto tasks = list_tasks(db, scope->column_int64(0), TaskFilter{.task_id = std::string(task_id)});
        if (!tasks)
        {
            return std::unexpected(tasks.error());
        }
        if (!tasks->empty())
        {
            return std::optional<TaskOverview>{std::move(tasks->front())};
        }
        return std::optional<TaskOverview>{};
    }

    std::expected<void, Error> add_work_links(
        Database& db, std::string_view owner_kind, std::string_view owner_id, const std::vector<WorkLink>& links)
    {
        // v21: questions carry links too (their `produced` decision);
        // goals deliberately do NOT (the tier test).
        // 'session' joins the list — orchestrator
        // (action="launch")'s own `session --spawned_by--> session` link,
        // the first owner_kind that isn't a work item.
        if (owner_kind != "plan" && owner_kind != "task" && owner_kind != "question" && owner_kind != "session")
        {
            return std::unexpected(
                Error{.code = 0, .message = "add_work_links: owner_kind must be 'plan', 'task', 'question', or 'session'"});
        }
        auto exists = row_exists(
            db,
            owner_kind == "plan"       ? "SELECT 1 FROM plan WHERE plan_id = ?"
            : owner_kind == "task"     ? "SELECT 1 FROM task WHERE task_id = ?"
            : owner_kind == "question" ? "SELECT 1 FROM question WHERE question_id = ?"
                                       : "SELECT 1 FROM agent_session WHERE session_id = ?",
            owner_id);
        if (!exists)
        {
            return std::unexpected(exists.error());
        }
        if (!*exists)
        {
            return std::unexpected(Error{
                .code = 0, .message = "add_work_links: no " + std::string(owner_kind) + " with id `" + std::string(owner_id) + "`"});
        }
        return insert_work_links(db, owner_kind, owner_id, links);
    }

    std::expected<RemoveLinkResult, Error> remove_task_link(
        Database& db, std::string_view task_id, const WorkLink& link, std::optional<std::int64_t> edited_by)
    {
        if (auto r = check_link_removable(link); !r)
        {
            return std::unexpected(r.error());
        }
        auto transaction = Transaction::begin(db);
        if (!transaction)
        {
            return std::unexpected(transaction.error());
        }
        auto exists = row_exists(db, "SELECT 1 FROM task WHERE task_id = ?", task_id);
        if (!exists)
        {
            return std::unexpected(exists.error());
        }
        if (!*exists)
        {
            return RemoveLinkResult::NoSuchTask;
        }
        auto removed = delete_task_waits_on_link(db, task_id, link, edited_by);
        if (!removed)
        {
            return std::unexpected(removed.error());
        }
        if (!*removed)
        {
            return RemoveLinkResult::NoSuchLink;
        }
        // What the task's card shows changed -- its updated_at says so, as
        // every update_task call does (the board's `since` filter reads it).
        auto touch = Statement::create(db, "UPDATE task SET updated_at = {NOW} WHERE task_id = ?");
        if (!touch)
        {
            return std::unexpected(touch.error());
        }
        if (auto r = touch->bind(1, task_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = touch->step(); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = transaction->commit(); !r)
        {
            return std::unexpected(r.error());
        }
        return RemoveLinkResult::Removed;
    }

    std::expected<Ledger, Error> work_ledger(Database& db, std::int64_t workspace_id)
    {
        auto plans = list_plans(db, workspace_id, "");
        if (!plans)
        {
            return std::unexpected(plans.error());
        }

        // The Ledger reads working-first: what's live, what's pending a
        // ruling, what shipped, then the history (updated_at DESC within
        // each band — list_plans' own order, kept by stable_sort).
        const auto status_rank = [](std::string_view status) {
            if (status == "active") return 0;
            if (status == "draft") return 1;
            if (status == "done") return 2;
            if (status == "superseded") return 3;
            return 4; // abandoned
        };
        std::stable_sort(plans->begin(), plans->end(), [&](const PlanOverview& a, const PlanOverview& b) {
            return status_rank(a.status) < status_rank(b.status);
        });

        // DISPATCH-MUTEX-7S: ONE workspace task read,
        // partitioned by plan, instead of one list_tasks per plan plus a
        // second full read for the todos. Each plan's tasks keep the order a
        // plan-filtered list_tasks returns (ORDER BY t.ordinal, t.task_id:
        // NULL ordinals first, then BINARY text order of the id).
        auto all_tasks = list_tasks(db, workspace_id, TaskFilter{});
        if (!all_tasks)
        {
            return std::unexpected(all_tasks.error());
        }
        // Every row lands in exactly one place (a todo, or its plan's
        // bucket), so each is moved at most once.
        Ledger ledger;
        std::unordered_map<std::string, std::vector<TaskOverview*>> tasks_by_plan;
        for (auto& task : *all_tasks)
        {
            if (!task.plan_id.empty())
            {
                tasks_by_plan[task.plan_id].push_back(&task);
            }
            else if (is_open_status(task.status))
            {
                ledger.open_todos.push_back(std::move(task));
            }
        }
        for (auto& [plan_id, tasks] : tasks_by_plan)
        {
            std::sort(tasks.begin(), tasks.end(), [](const TaskOverview* a, const TaskOverview* b) {
                if (a->ordinal.has_value() != b->ordinal.has_value())
                {
                    return !a->ordinal.has_value();
                }
                if (a->ordinal && *a->ordinal != *b->ordinal)
                {
                    return *a->ordinal < *b->ordinal;
                }
                return a->task_id < b->task_id;
            });
        }

        ledger.plans.reserve(plans->size());
        for (auto& plan : *plans)
        {
            LedgerEntry entry{.plan = std::move(plan), .open_tasks = {}, .open_questions = {}};
            if (auto tasks = tasks_by_plan.find(entry.plan.plan_id); tasks != tasks_by_plan.end())
            {
                for (auto* task : tasks->second)
                {
                    if (is_open_status(task->status))
                    {
                        entry.open_tasks.push_back(std::move(*task));
                    }
                }
            }
            auto questions = list_questions(
                db, workspace_id, QuestionFilter{.plan_id = entry.plan.plan_id, .status = std::string("open")});
            if (!questions)
            {
                return std::unexpected(questions.error());
            }
            entry.open_questions = std::move(*questions);
            ledger.plans.push_back(std::move(entry));
        }

        auto loose_questions = list_questions(db, workspace_id, QuestionFilter{.plan_id = std::nullopt, .status = std::string("open")});
        if (!loose_questions)
        {
            return std::unexpected(loose_questions.error());
        }
        for (auto& question : *loose_questions)
        {
            if (question.plan_id.empty())
            {
                ledger.open_loose_questions.push_back(std::move(question));
            }
        }
        return ledger;
    }

    std::expected<std::vector<WorkRecallHit>, Error> recall_work_hits(Database& db, std::string_view word, int limit)
    {
        // A prefix match of `word` (SearchIndex::recall_work -- FTS5's
        // prefix star today); `word` is a bare token by the recall
        // reducer's guarantee, so no escaping is needed. The engine
        // resolves each match to its live entity in one pass; a superseded
        // plan simply disappears.
        auto matches = search_index(db).recall_work(db, word, std::max(limit, 1));
        if (!matches)
        {
            return std::unexpected(matches.error());
        }

        std::vector<WorkRecallHit> out;
        out.reserve(matches->size());
        for (auto& match : *matches)
        {
            out.push_back(WorkRecallHit{
                .work_id = std::move(match.owner_id),
                .work_kind = std::move(match.owner_kind),
                .status = std::move(match.status),
                .title = std::move(match.title),
                .body = std::move(match.body),
                .workspace_id = match.workspace_id,
                .bm25 = match.bm25,
            });
        }
        return out;
    }

    std::expected<void, Error> link_tasks_worked_in_session(Database& db, std::string_view session_id)
    {
        auto stmt = Statement::create(
            db,
            "INSERT INTO work_link (owner_kind, owner_id, target_kind, target_id, relation) "
            "SELECT 'task', task_id, 'session', ?1, 'worked_in' FROM task "
            "WHERE updated_at >= (SELECT created_at FROM memory WHERE memory_id = ?1) "
            "ON CONFLICT(owner_kind, owner_id, target_kind, target_id, relation) DO NOTHING");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = stmt->bind(1, session_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = stmt->step(); !r)
        {
            return std::unexpected(r.error());
        }
        return {};
    }

    std::vector<std::pair<std::string, std::string>> list_task_goal_overrides(Database& db, std::int64_t workspace_id)
    {
        std::vector<std::pair<std::string, std::string>> out;
        auto override_stmt = Statement::create(
            db,
            "SELECT DISTINCT plan_id, goal_id FROM task WHERE workspace_id = ? AND plan_id IS NOT NULL AND goal_id IS NOT NULL");
        if (override_stmt && override_stmt->bind(1, workspace_id))
        {
            while (true)
            {
                auto row = override_stmt->step();
                if (!row || !*row)
                {
                    break;
                }
                out.emplace_back(override_stmt->column_text(0), override_stmt->column_text(1));
            }
        }
        return out;
    }

    std::expected<std::optional<std::int64_t>, Error> find_work_entity_workspace_id(Database& db, std::string_view kind, std::string_view id)
    {
        // The "stage" arm resolves through its parent goal
        // — goal_stage carries no workspace_id column of its own,
        // scoped only via goal_id.
        const char* sql = kind == "plan"     ? "SELECT workspace_id FROM plan WHERE plan_id = ?"
                          : kind == "task"    ? "SELECT workspace_id FROM task WHERE task_id = ?"
                          : kind == "goal"    ? "SELECT workspace_id FROM goal WHERE goal_id = ?"
                          : kind == "stage"   ? "SELECT g.workspace_id FROM goal_stage gs JOIN goal g ON g.goal_id = gs.goal_id WHERE gs.stage_id = ?"
                                              : "SELECT workspace_id FROM question WHERE question_id = ?";
        auto stmt = Statement::create(db, sql);
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = stmt->bind(1, id); !r)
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
            return std::optional<std::int64_t>{};
        }
        return std::optional<std::int64_t>{stmt->column_int64(0)};
    }

    std::expected<Statement, Error> prepare_goal_workspace_query(Database& db, std::string_view goal_id)
    {
        auto scope_stmt = Statement::create(db, "SELECT workspace_id FROM goal WHERE goal_id = ?");
        if (!scope_stmt)
        {
            return std::unexpected(scope_stmt.error());
        }
        if (auto r = scope_stmt->bind(1, goal_id); !r)
        {
            return std::unexpected(r.error());
        }
        return std::move(*scope_stmt);
    }

    std::expected<Statement, Error> prepare_plan_scope_query(Database& db, std::string_view plan_id)
    {
        auto scope_stmt = Statement::create(db, "SELECT workspace_id, repo_id FROM plan WHERE plan_id = ?");
        if (!scope_stmt)
        {
            return std::unexpected(scope_stmt.error());
        }
        if (auto r = scope_stmt->bind(1, plan_id); !r)
        {
            return std::unexpected(r.error());
        }
        return std::move(*scope_stmt);
    }

    std::expected<Statement, Error> prepare_question_prior_decision_query(Database& db, std::string_view question_id)
    {
        auto prior = Statement::create(
            db,
            "SELECT m.memory_id FROM work_link wl JOIN memory m ON m.memory_id = wl.target_id "
            "WHERE wl.owner_kind = 'question' AND wl.owner_id = ? AND wl.relation = 'produced' AND m.superseded_by IS NULL "
            "ORDER BY m.created_at DESC LIMIT 1");
        if (!prior)
        {
            return std::unexpected(prior.error());
        }
        if (auto r = prior->bind(1, question_id); !r)
        {
            return std::unexpected(r.error());
        }
        return std::move(*prior);
    }

    // Moved unchanged from Mcp/AgentSessionJson.cpp
    // (batch_session_backlinks_chunk).
    std::expected<void, Error> list_session_backlinks_chunk(
        Database& db, const std::vector<std::string>& ids, std::unordered_map<std::string, std::vector<BacklinkRow>>& out)
    {
        std::string placeholders;
        placeholders.reserve(ids.size() * 2);
        for (std::size_t i = 0; i < ids.size(); ++i)
        {
            placeholders += (i == 0) ? "?" : ", ?";
        }

        const std::string sql =
            "SELECT wl.target_id, 'plan', p.plan_id, p.title, p.status, '', wl.relation "
            "FROM work_link wl JOIN plan p ON p.plan_id = wl.owner_id "
            "WHERE wl.owner_kind = 'plan' AND wl.target_kind = 'session' AND wl.target_id IN (" +
            placeholders +
            ") "
            "UNION ALL "
            "SELECT wl.target_id, 'task', t.task_id, t.title, t.status, COALESCE(t.plan_id, ''), wl.relation "
            "FROM work_link wl JOIN task t ON t.task_id = wl.owner_id "
            "WHERE wl.owner_kind = 'task' AND wl.target_kind = 'session' AND wl.target_id IN (" +
            placeholders +
            ") "
            "UNION ALL "
            "SELECT wl.target_id, 'question', q.question_id, q.title, q.status, COALESCE(q.plan_id, ''), wl.relation "
            "FROM work_link wl JOIN question q ON q.question_id = wl.owner_id "
            "WHERE wl.owner_kind = 'question' AND wl.target_kind = 'session' AND wl.target_id IN (" +
            placeholders +
            ") "
            "UNION ALL "
            "SELECT wl.target_id, 'session', s.session_id, COALESCE(s.title, ''), s.status, '', wl.relation "
            "FROM work_link wl JOIN agent_session s ON s.session_id = wl.owner_id "
            "WHERE wl.owner_kind = 'session' AND wl.target_kind = 'session' AND wl.target_id IN (" +
            placeholders +
            ") "
            "ORDER BY 1, 2, 3";

        auto stmt = Storage::Statement::create(db, sql);
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        int index = 1;
        for (int group = 0; group < 4; ++group)
        {
            for (const auto& id : ids)
            {
                if (auto r = stmt->bind(index++, id); !r)
                {
                    return std::unexpected(r.error());
                }
            }
        }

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
            const std::string target_id = stmt->column_text(0);
            out[target_id].push_back(Storage::BacklinkRow{
                .owner_kind = stmt->column_text(1),
                .owner_id = stmt->column_text(2),
                .owner_title = stmt->column_text(3),
                .owner_status = stmt->column_text(4),
                .owner_plan_id = stmt->column_text(5),
                .relation = stmt->column_text(6),
            });
        }
        return {};
    }

    std::optional<ReleaseOriginRow> find_release_for_origin(Database& db, std::string_view kind, std::string_view id)
    {
        std::string sql;
        if (kind == "task")
        {
            sql = "SELECT g.goal_id, COALESCE(g.tag, ''), g.title, g.status, COALESCE(s.stage_id, ''), COALESCE(s.title, ''), "
                  "COALESCE(s.status, '') FROM task t LEFT JOIN plan p ON p.plan_id = t.plan_id "
                  "JOIN goal g ON g.goal_id = COALESCE(t.goal_id, p.goal_id) "
                  "LEFT JOIN goal_stage s ON s.goal_id = g.goal_id AND s.stage_id = COALESCE(t.stage_id, p.stage_id) "
                  "WHERE t.task_id = ?1";
        }
        else if (kind == "plan")
        {
            sql = "SELECT g.goal_id, COALESCE(g.tag, ''), g.title, g.status, COALESCE(s.stage_id, ''), COALESCE(s.title, ''), "
                  "COALESCE(s.status, '') FROM plan p JOIN goal g ON g.goal_id = p.goal_id "
                  "LEFT JOIN goal_stage s ON s.goal_id = g.goal_id AND s.stage_id = p.stage_id WHERE p.plan_id = ?1";
        }
        else if (kind == "question")
        {
            sql = "SELECT g.goal_id, COALESCE(g.tag, ''), g.title, g.status, COALESCE(s.stage_id, ''), COALESCE(s.title, ''), "
                  "COALESCE(s.status, '') FROM question q JOIN plan p ON p.plan_id = q.plan_id "
                  "JOIN goal g ON g.goal_id = p.goal_id "
                  "LEFT JOIN goal_stage s ON s.goal_id = g.goal_id AND s.stage_id = p.stage_id WHERE q.question_id = ?1";
        }
        else
        {
            return std::nullopt;
        }
        auto stmt = Statement::create(db, sql);
        if (!stmt || !stmt->bind(1, id))
        {
            return std::nullopt;
        }
        auto row = stmt->step();
        if (!row || !*row)
        {
            return std::nullopt;
        }
        ReleaseOriginRow release;
        release.goal_id = stmt->column_text(0);
        release.tag = stmt->column_text(1);
        release.title = stmt->column_text(2);
        release.status = stmt->column_text(3);
        release.stage_id = stmt->column_text(4);
        release.stage_title = stmt->column_text(5);
        release.stage_status = stmt->column_text(6);
        return release;
    }

    std::expected<std::vector<SessionSpawnLinkRow>, Error> list_session_spawn_links(Database& db, std::span<const std::string> session_ids)
    {
        std::string placeholders;
        for (std::size_t i = 0; i < session_ids.size(); ++i)
        {
            placeholders += (i == 0) ? "?" : ", ?";
        }
        auto stmt = Statement::create(
            db,
            "SELECT target_id, owner_kind, owner_id, relation FROM work_link WHERE target_kind = 'session' "
            "AND relation IN ('spawned', 'spawned_by') AND target_id IN (" + placeholders + ") ORDER BY {SEQ}");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        int bind_index = 1;
        for (const auto& id : session_ids)
        {
            if (auto r = stmt->bind(bind_index++, std::string_view(id)); !r)
            {
                return std::unexpected(r.error());
            }
        }
        std::vector<SessionSpawnLinkRow> out;
        while (true)
        {
            auto step = stmt->step();
            if (!step)
            {
                return std::unexpected(step.error());
            }
            if (!*step)
            {
                break;
            }
            SessionSpawnLinkRow row;
            row.target_id = stmt->column_text(0);
            row.owner_kind = stmt->column_text(1);
            row.owner_id = stmt->column_text(2);
            row.relation = stmt->column_text(3);
            out.push_back(std::move(row));
        }
        return out;
    }

    std::expected<std::optional<std::int64_t>, Error> lookup_goal_workspace_id(Database& db, std::string_view goal_id)
    {
        auto stmt = Statement::create(db, "SELECT workspace_id FROM goal WHERE goal_id = ?1");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto bound = stmt->bind(1, goal_id); !bound)
        {
            return std::unexpected(bound.error());
        }
        auto row = stmt->step();
        if (!row)
        {
            return std::unexpected(row.error());
        }
        if (!*row)
        {
            return std::optional<std::int64_t>{};
        }
        return std::optional<std::int64_t>{stmt->column_int64(0)};
    }

    std::expected<void, Error> check_work_organisation(Database& db, std::int64_t workspace_id, std::string_view name)
    {
        if (name.empty())
        {
            return {};
        }
        auto chart = find_org_chart(db, workspace_id, name);
        if (!chart)
        {
            return std::unexpected(chart.error());
        }
        if (!*chart)
        {
            return std::unexpected(Error{.code = 0,
                .message = "organisation \"" + std::string(name) +
                    "\" is not an org chart of this workspace (list them: GET /api/workspaces/:slug/org-charts); pass \"\" to clear"});
        }
        return {};
    }

    std::expected<void, Error> set_work_organisation(
        Database& db, std::string_view entity_kind, std::string_view entity_id, std::string_view name, std::optional<std::int64_t> edited_by)
    {
        const bool is_task = entity_kind == "task";
        if (!is_task && entity_kind != "plan")
        {
            return std::unexpected(Error{.code = 0, .message = "organisation applies to a plan or a task, not a " + std::string(entity_kind)});
        }
        auto workspace_id = find_work_entity_workspace_id(db, entity_kind, entity_id);
        if (!workspace_id)
        {
            return std::unexpected(workspace_id.error());
        }
        if (!*workspace_id)
        {
            return std::unexpected(Error{.code = 0, .message = "no " + std::string(entity_kind) + " with id `" + std::string(entity_id) + "`"});
        }
        if (auto checked = check_work_organisation(db, **workspace_id, name); !checked)
        {
            return std::unexpected(checked.error());
        }
        std::optional<std::int64_t> chart_id;
        if (!name.empty())
        {
            auto chart = find_org_chart(db, **workspace_id, name);
            if (!chart)
            {
                return std::unexpected(chart.error());
            }
            chart_id = (*chart)->chart_id;
        }
        const char* current_sql = is_task
            ? "SELECT COALESCE((SELECT oc.name FROM org_chart oc WHERE oc.chart_id = t.org_chart_id), '') FROM task t WHERE t.task_id = ?"
            : "SELECT COALESCE((SELECT oc.name FROM org_chart oc WHERE oc.chart_id = p.org_chart_id), '') FROM plan p WHERE p.plan_id = ?";
        auto old_name = read_current_value(db, current_sql, entity_id);
        if (!old_name)
        {
            return std::unexpected(old_name.error());
        }
        if (*old_name == name)
        {
            return {};
        }
        std::optional<Transaction> own;
        if (!db.in_transaction())
        {
            auto begun = Transaction::begin(db);
            if (!begun)
            {
                return std::unexpected(begun.error());
            }
            own.emplace(std::move(*begun));
        }
        const std::string transition = "\"" + *old_name + "\" -> \"" + std::string(name) + "\"";
        if (auto r = record_edit_history(db, entity_kind, entity_id, "organisation", *old_name, edited_by, std::string_view(transition)); !r)
        {
            return std::unexpected(r.error());
        }
        auto update = Statement::create(
            db, is_task ? "UPDATE task SET org_chart_id = ? WHERE task_id = ?" : "UPDATE plan SET org_chart_id = ? WHERE plan_id = ?");
        if (!update)
        {
            return std::unexpected(update.error());
        }
        if (chart_id)
        {
            if (auto r = update->bind(1, *chart_id); !r)
            {
                return std::unexpected(r.error());
            }
        }
        else if (auto r = update->bind_null(1); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = update->bind(2, entity_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = update->step(); !r)
        {
            return std::unexpected(r.error());
        }
        if (own)
        {
            if (auto r = own->commit(); !r)
            {
                return std::unexpected(r.error());
            }
        }
        return {};
    }
} // namespace kaarne::Storage
