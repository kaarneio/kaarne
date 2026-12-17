// SPDX-License-Identifier: AGPL-3.0-or-later
// See NameOps.hpp.
#include "kaarne/Storage/NameOps.hpp"

#include "kaarne/Storage/MemoryStore.hpp"
#include "kaarne/Storage/QueryNormalize.hpp"
#include "kaarne/Storage/Statement.hpp"
#include "kaarne/Storage/WorkspaceStore.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <chrono>
#include <format>
#include <map>
#include <set>
#include <string>
#include <unordered_set>
#include <utility>
#include <tuple>
#include <variant>
#include <vector>

namespace kaarne::Storage
{
    namespace
    {
        using Bind = std::variant<std::monostate, std::int64_t, std::string>;

        [[nodiscard]] Error name_error(std::string_view kind, std::string message)
        {
            return Error{.code = 0, .message = std::string(kind) + ": " + std::move(message)};
        }

        [[nodiscard]] std::string utc_now()
        {
            return std::format("{:%Y-%m-%d %H:%M:%S}", std::chrono::floor<std::chrono::seconds>(std::chrono::system_clock::now()));
        }

        [[nodiscard]] std::expected<Statement, Error> prepared(Database& db, std::string_view sql, const std::vector<Bind>& binds)
        {
            auto stmt = Statement::create(db, sql);
            if (!stmt)
            {
                return std::unexpected(stmt.error());
            }
            for (std::size_t i = 0; i < binds.size(); ++i)
            {
                const int index = static_cast<int>(i + 1);
                std::expected<void, Error> bound;
                if (const auto* number = std::get_if<std::int64_t>(&binds[i]))
                {
                    bound = stmt->bind(index, *number);
                }
                else if (const auto* text = std::get_if<std::string>(&binds[i]))
                {
                    bound = stmt->bind(index, std::string_view(*text));
                }
                else
                {
                    bound = stmt->bind_null(index);
                }
                if (!bound)
                {
                    return std::unexpected(bound.error());
                }
            }
            return std::move(*stmt);
        }

        [[nodiscard]] std::expected<void, Error> exec(Database& db, std::string_view sql, const std::vector<Bind>& binds = {})
        {
            auto stmt = prepared(db, sql, binds);
            if (!stmt)
            {
                return std::unexpected(stmt.error());
            }
            if (auto r = stmt->step(); !r)
            {
                return std::unexpected(r.error());
            }
            return {};
        }

        template <typename OnRow>
        [[nodiscard]] std::expected<void, Error> each(Database& db, std::string_view sql, const std::vector<Bind>& binds, OnRow&& on_row)
        {
            auto stmt = prepared(db, sql, binds);
            if (!stmt)
            {
                return std::unexpected(stmt.error());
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
                    return {};
                }
                on_row(*stmt);
            }
        }

        [[nodiscard]] std::expected<std::int64_t, Error> count(Database& db, std::string_view sql, const std::vector<Bind>& binds)
        {
            std::int64_t out = 0;
            if (auto r = each(db, sql, binds, [&out](const Statement& s) { out = s.column_int64(0); }); !r)
            {
                return std::unexpected(r.error());
            }
            return out;
        }

        [[nodiscard]] std::string opt_text(const Statement& s, int column)
        {
            return s.column_is_null(column) ? std::string{} : s.column_text(column);
        }

        [[nodiscard]] std::string lower(std::string_view text)
        {
            std::string out(text);
            for (auto& c : out)
            {
                if (c >= 'A' && c <= 'Z')
                {
                    c = static_cast<char>(c - 'A' + 'a');
                }
            }
            return out;
        }

        // A LIKE pattern matching `text` anywhere, literally ('!' escapes), lower-cased.
        [[nodiscard]] std::string like_anywhere(std::string_view text)
        {
            std::string out = "%";
            for (char c : lower(text))
            {
                if (c == '%' || c == '_' || c == '!')
                {
                    out += '!';
                }
                out += c;
            }
            return out + "%";
        }

        [[nodiscard]] std::string job_suffix(std::string_view job_id)
        {
            return "|job " + std::string(job_id);
        }

        [[nodiscard]] std::expected<std::optional<std::int64_t>, Error> live_workspace_id(Database& db, std::string_view slug)
        {
            std::optional<std::int64_t> out;
            if (auto r = each(db, "SELECT workspace_id FROM workspace WHERE slug = ?1", {std::string(slug)},
                              [&out](const Statement& s) { out = s.column_int64(0); });
                !r)
            {
                return std::unexpected(r.error());
            }
            return out;
        }

        [[nodiscard]] std::expected<std::string, Error> workspace_slug_of(Database& db, std::int64_t workspace_id)
        {
            std::string out = std::to_string(workspace_id);
            if (auto r = each(db, "SELECT slug FROM workspace WHERE workspace_id = ?1", {workspace_id},
                              [&out](const Statement& s) { out = s.column_text(0); });
                !r)
            {
                return std::unexpected(r.error());
            }
            return out;
        }

        // ---- the marks ----------------------------------------------------------------------------------------

        // One moved mark for a memory: a memory_link row, written once per job.
        [[nodiscard]] std::expected<bool, Error> mark_memory(Database& db, const std::string& memory_id, const std::string& from,
                                                             const std::string& to, const std::string& job_id)
        {
            bool present = false;
            const std::string suffix = job_suffix(job_id);
            if (auto r = each(db, "SELECT target_id FROM memory_link WHERE memory_id = ?1 AND target_kind = 'moved' AND relation = 'moved'",
                              {memory_id}, [&](const Statement& s) { present = present || s.column_text(0).ends_with(suffix); });
                !r)
            {
                return std::unexpected(r.error());
            }
            if (present)
            {
                return false;
            }
            const std::string target = utc_now() + "|" + from + "->" + to + suffix;
            if (auto r = exec(db,
                              "INSERT INTO memory_link (memory_id, target_kind, target_id, relation) VALUES (?1, 'moved', ?2, 'moved') "
                              "ON CONFLICT(memory_id, target_kind, target_id, relation) DO NOTHING",
                              {memory_id, target});
                !r)
            {
                return std::unexpected(r.error());
            }
            return true;
        }

        // One moved mark (the trail row) for a plan / task / question: a work_edit_history row, written once per job.
        [[nodiscard]] std::expected<bool, Error> mark_work(Database& db, std::string_view entity_kind, const std::string& entity_id,
                                                           const std::string& from, const std::string& to, const std::string& job_id)
        {
            bool present = false;
            const std::string suffix = job_suffix(job_id);
            if (auto r = each(db, "SELECT reason FROM work_edit_history WHERE entity_kind = ?1 AND entity_id = ?2 AND field_name = 'moved'",
                              {std::string(entity_kind), entity_id},
                              [&](const Statement& s) { present = present || opt_text(s, 0).ends_with(suffix); });
                !r)
            {
                return std::unexpected(r.error());
            }
            if (present)
            {
                return false;
            }
            if (auto r = exec(db,
                              "INSERT INTO work_edit_history (history_id, entity_kind, entity_id, field_name, old_value, edited_by, edited_at, reason) "
                              "VALUES ({NEWID()}, ?1, ?2, 'moved', ?3, NULL, ?4, ?5)",
                              {std::string(entity_kind), entity_id, from, utc_now(), from + "->" + to + suffix});
                !r)
            {
                return std::unexpected(r.error());
            }
            return true;
        }

        // "<from>-><to><rest>" split at the first "->".
        [[nodiscard]] std::optional<std::pair<std::string, std::string>> split_arrow(std::string_view text)
        {
            const auto arrow = text.find("->");
            if (arrow == std::string_view::npos)
            {
                return std::nullopt;
            }
            return std::pair<std::string, std::string>{std::string(text.substr(0, arrow)), std::string(text.substr(arrow + 2))};
        }

        // The JSON shape of one report row.
        [[nodiscard]] nlohmann::json row_json(std::string_view row, const std::string& id, const std::string& title, const std::string& from,
                                              const std::string& to)
        {
            return nlohmann::json{{"row", row}, {"id", id}, {"title", title}, {"from", from}, {"to", to}};
        }

        void push_capped(nlohmann::json& list, nlohmann::json item)
        {
            if (list.size() < kNameOpsListed)
            {
                list.push_back(std::move(item));
            }
        }

        // ---- workspace links ---------------------------------------------------------------------------------------

        [[nodiscard]] std::expected<nlohmann::json, Error> links_of(Database& db, const std::vector<std::int64_t>& workspaces)
        {
            nlohmann::json links = nlohmann::json::array();
            std::set<std::pair<std::int64_t, std::int64_t>> seen;
            for (const auto workspace_id : workspaces)
            {
                std::vector<std::pair<std::int64_t, std::int64_t>> rows;
                if (auto r = each(db,
                                  "SELECT from_workspace_id, to_workspace_id FROM workspace_link WHERE from_workspace_id = ?1 OR to_workspace_id = ?1 "
                                  "ORDER BY from_workspace_id, to_workspace_id",
                                  {workspace_id}, [&rows](const Statement& s) { rows.emplace_back(s.column_int64(0), s.column_int64(1)); });
                    !r)
                {
                    return std::unexpected(r.error());
                }
                for (const auto& [from, to] : rows)
                {
                    if (!seen.insert({from, to}).second)
                    {
                        continue;
                    }
                    auto from_slug = workspace_slug_of(db, from);
                    auto to_slug = workspace_slug_of(db, to);
                    if (!from_slug || !to_slug)
                    {
                        return std::unexpected(!from_slug ? from_slug.error() : to_slug.error());
                    }
                    links.push_back(nlohmann::json{{"from", *from_slug}, {"to", *to_slug}});
                }
            }
            return links;
        }

        [[nodiscard]] std::expected<void, Error> remove_links_of(Database& db, const std::vector<std::int64_t>& workspaces)
        {
            for (const auto workspace_id : workspaces)
            {
                if (auto r = exec(db, "DELETE FROM workspace_link WHERE from_workspace_id = ?1 OR to_workspace_id = ?1", {workspace_id}); !r)
                {
                    return std::unexpected(r.error());
                }
            }
            return {};
        }

        // ============================================================================================================
        // move_repo
        // ============================================================================================================

        constexpr std::string_view kMoveRepo = "move_repo";

        struct WorkItem
        {
            std::string kind; // plan | task | question | memory | session
            std::string id;
            std::string title;
            std::string extra; // plan id of a task / question; status of a session; goal id of a plan
        };

        // Everything the move of one repo touches, read in one pass (read-only).
        struct MoveRepoPlan
        {
            std::int64_t repo_id = 0;
            std::string root_path;
            std::int64_t from_id = 0;
            std::int64_t to_id = 0;
            bool moved_already = false; // the repo already sits in `to` (a resumed job)
            std::string old_key;
            std::string new_key;
            std::string old_name;
            std::string new_name;
            std::vector<WorkItem> memories;        // bound by repo_id
            std::vector<WorkItem> ticked_memories; // unbound, ticked
            std::vector<WorkItem> plans;           // bound by repo_id
            std::vector<WorkItem> ticked_plans;    // unbound, ticked
            std::vector<WorkItem> plan_tasks;
            std::vector<WorkItem> plan_questions;
            std::vector<WorkItem> loose_tasks;
            std::vector<WorkItem> loose_questions;
            std::vector<WorkItem> sessions;
            std::vector<WorkItem> optional;     // unbound plans / memories whose text names the repo (tickable)
            std::vector<WorkItem> stays_behind; // tasks / questions with repo_id = the repo whose plan stays
            std::vector<WorkItem> goal_kept;    // moving plans bound to a goal of the old workspace
            nlohmann::json links = nlohmann::json::array();
            // The linking workspace slug of every repo_link row that points AT the
            // repo. Reported only: the job never removes, moves or alters one,
            // so these do not count toward expectedCount. The dry run lists them;
            // every link is kept EXCEPT the one that would point from the target workspace
            // to its own repo -- it means nothing there, so it is removed at apply and named in repo_links_removed.
            nlohmann::json repo_links = nlohmann::json::array();
            std::vector<std::string> repo_links_removed; // the target workspace's slug when it links to the repo, else empty
            nlohmann::json collisions = nlohmann::json::array();
            std::vector<std::string> not_ready;
        };

        [[nodiscard]] std::expected<std::vector<WorkItem>, Error> read_items(Database& db, std::string_view kind, std::string_view sql,
                                                                             const std::vector<Bind>& binds)
        {
            std::vector<WorkItem> out;
            if (auto r = each(db, sql, binds,
                              [&](const Statement& s) {
                                  out.push_back(WorkItem{.kind = std::string(kind), .id = s.column_text(0), .title = opt_text(s, 1),
                                                         .extra = opt_text(s, 2)});
                              });
                !r)
            {
                return std::unexpected(r.error());
            }
            return out;
        }

        [[nodiscard]] std::string id_list_sql(const std::vector<std::string>& ids, int first_param)
        {
            std::string out;
            for (std::size_t i = 0; i < ids.size(); ++i)
            {
                out += (i == 0 ? "?" : ", ?") + std::to_string(first_param + static_cast<int>(i));
            }
            return out.empty() ? std::string("NULL") : out;
        }

        [[nodiscard]] std::expected<MoveRepoPlan, Error> plan_move_repo(Database& db, const MoveRepoParams& params)
        {
            MoveRepoPlan plan;
            auto resolved = resolve_repo_name(db, params.repo);
            if (!resolved)
            {
                return std::unexpected(resolved.error());
            }
            if (!*resolved)
            {
                return std::unexpected(name_error(kMoveRepo, "no repo answers to \"" + params.repo + "\""));
            }
            plan.repo_id = (*resolved)->repo_id;
            plan.root_path = (*resolved)->root_path;
            auto from_id = live_workspace_id(db, params.from);
            auto to_id = live_workspace_id(db, params.to);
            if (!from_id || !to_id)
            {
                return std::unexpected(!from_id ? from_id.error() : to_id.error());
            }
            if (!*from_id)
            {
                return std::unexpected(name_error(kMoveRepo, "no workspace has the slug \"" + params.from + "\""));
            }
            if (!*to_id)
            {
                return std::unexpected(name_error(kMoveRepo, "no workspace has the slug \"" + params.to +
                                                                 "\"; create it first (kaarne --add-workspace " + params.to + ")"));
            }
            plan.from_id = **from_id;
            plan.to_id = **to_id;
            const auto current = (*resolved)->workspace_id;
            if (current == plan.to_id)
            {
                plan.moved_already = true;
            }
            else if (current != plan.from_id)
            {
                return std::unexpected(name_error(kMoveRepo, "\"" + (*resolved)->live_name + "\" is not in workspace \"" + params.from +
                                                                 "\" (it is " + ((*resolved)->workspace_id ? "in another one" : "in no workspace") +
                                                                 "); a repo with no workspace is bound with --assign-repo"));
            }
            plan.new_key = params.key.empty() ? (*resolved)->repo_key : params.key;
            if (plan.moved_already)
            {
                // The repo row already moved: the old name is the one this kind of job recorded (or the input).
                plan.old_key = (*resolved)->repo_key;
                plan.old_name = params.repo;
                plan.new_name = (*resolved)->live_name;
                plan.new_key = (*resolved)->repo_key;
            }
            else
            {
                plan.old_key = (*resolved)->repo_key;
                plan.old_name = (*resolved)->live_name;
                plan.new_name = params.to + "/" + plan.new_key;
            }

            // A key the target already holds (stored, or implied by a NULL key's root_path).
            if (!plan.moved_already)
            {
                if (auto r = each(db, "SELECT repo_id, root_path, repo_key FROM repo WHERE workspace_id = ?1 AND repo_id <> ?2", {plan.to_id, plan.repo_id},
                                  [&](const Statement& s) {
                                      const std::string key = s.column_is_null(2) ? derived_repo_key(s.column_text(1)) : s.column_text(2);
                                      if (key == plan.new_key)
                                      {
                                          plan.collisions.push_back(nlohmann::json{{"name", params.to + "/" + key},
                                                                                   {"repoId", s.column_int64(0)},
                                                                                   {"rootPath", s.column_text(1)},
                                                                                   {"why", "workspace \"" + params.to + "\" already holds the key \"" + key +
                                                                                               "\"; pass another key"}});
                                      }
                                  });
                    !r)
                {
                    return std::unexpected(r.error());
                }
                if (!plan.collisions.empty())
                {
                    plan.not_ready.push_back("the key \"" + plan.new_key + "\" is already taken in \"" + params.to + "\" (see collisions)");
                }
            }

            const std::int64_t r_id = plan.repo_id;
            const std::int64_t from = plan.from_id;
            const std::int64_t to = plan.to_id;
            auto memories = read_items(db, "memory",
                                       "SELECT memory_id, title, '' FROM memory WHERE repo_id = ?1 AND (workspace_id IS NULL OR workspace_id <> ?2) "
                                       "ORDER BY memory_id",
                                       {r_id, to});
            auto plans = read_items(db, "plan", "SELECT plan_id, title, goal_id FROM plan WHERE repo_id = ?1 AND workspace_id = ?2 ORDER BY plan_id",
                                    {r_id, from});
            auto loose_tasks = read_items(db, "task",
                                          "SELECT task_id, title, '' FROM task WHERE plan_id IS NULL AND repo_id = ?1 AND workspace_id = ?2 ORDER BY task_id",
                                          {r_id, from});
            auto loose_questions = read_items(
                db, "question", "SELECT question_id, title, '' FROM question WHERE plan_id IS NULL AND repo_id = ?1 AND workspace_id = ?2 ORDER BY question_id",
                {r_id, from});
            auto sessions = read_items(db, "session",
                                       "SELECT session_id, title, status FROM agent_session WHERE scope_repo_id = ?1 AND workspace_id = ?2 ORDER BY session_id",
                                       {r_id, from});
            if (!memories || !plans || !loose_tasks || !loose_questions || !sessions)
            {
                return std::unexpected(!memories ? memories.error()
                                                 : !plans ? plans.error()
                                                          : !loose_tasks ? loose_tasks.error() : !loose_questions ? loose_questions.error() : sessions.error());
            }
            plan.memories = std::move(*memories);
            plan.plans = std::move(*plans);
            plan.loose_tasks = std::move(*loose_tasks);
            plan.loose_questions = std::move(*loose_questions);
            plan.sessions = std::move(*sessions);

            // The ticked rows: an unbound plan or memory of the old workspace each.
            std::set<std::string> bound_plan_ids;
            for (const auto& item : plan.plans)
            {
                bound_plan_ids.insert(item.id);
            }
            for (const auto& id : params.take)
            {
                if (bound_plan_ids.contains(id))
                {
                    continue; // bound already: it goes anyway
                }
                auto as_plan = read_items(db, "plan", "SELECT plan_id, title, goal_id FROM plan WHERE plan_id = ?1 AND workspace_id = ?2 AND repo_id IS NULL",
                                          {id, from});
                auto as_memory = read_items(db, "memory",
                                            "SELECT memory_id, title, '' FROM memory WHERE memory_id = ?1 AND workspace_id = ?2 AND repo_id IS NULL",
                                            {id, from});
                if (!as_plan || !as_memory)
                {
                    return std::unexpected(!as_plan ? as_plan.error() : as_memory.error());
                }
                if (!as_plan->empty())
                {
                    plan.ticked_plans.push_back(std::move(as_plan->front()));
                }
                else if (!as_memory->empty())
                {
                    plan.ticked_memories.push_back(std::move(as_memory->front()));
                }
                else if (!plan.moved_already)
                {
                    plan.not_ready.push_back("the ticked row \"" + id + "\" is not an unbound plan or memory of \"" + params.from + "\"");
                }
            }

            // The tasks and questions that go with every moving plan (all of them, whatever their own repo_id).
            std::set<std::string> moving_plan_ids = bound_plan_ids;
            for (const auto& item : plan.ticked_plans)
            {
                moving_plan_ids.insert(item.id);
            }
            for (const auto& plan_id : moving_plan_ids)
            {
                auto tasks = read_items(db, "task", "SELECT task_id, title, plan_id FROM task WHERE plan_id = ?1 AND workspace_id = ?2 ORDER BY task_id",
                                        {plan_id, from});
                auto questions = read_items(db, "question",
                                            "SELECT question_id, title, plan_id FROM question WHERE plan_id = ?1 AND workspace_id = ?2 ORDER BY question_id",
                                            {plan_id, from});
                if (!tasks || !questions)
                {
                    return std::unexpected(!tasks ? tasks.error() : questions.error());
                }
                plan.plan_tasks.insert(plan.plan_tasks.end(), tasks->begin(), tasks->end());
                plan.plan_questions.insert(plan.plan_questions.end(), questions->begin(), questions->end());
            }
            for (const auto* group : {&plan.plans, &plan.ticked_plans})
            {
                for (const auto& item : *group)
                {
                    if (!item.extra.empty())
                    {
                        plan.goal_kept.push_back(item);
                    }
                }
            }

            // Rows bound to the repo that stay (their plan stays): a scoped search hides them (Search.cpp allows_row).
            for (const auto& [kind, sql] : std::vector<std::pair<std::string, std::string>>{
                     {"task", "SELECT task_id, title, plan_id FROM task WHERE repo_id = ?1 AND workspace_id = ?2 AND plan_id IS NOT NULL ORDER BY task_id"},
                     {"question", "SELECT question_id, title, plan_id FROM question WHERE repo_id = ?1 AND workspace_id = ?2 AND plan_id IS NOT NULL "
                                  "ORDER BY question_id"}})
            {
                auto rows = read_items(db, kind, sql, {r_id, from});
                if (!rows)
                {
                    return std::unexpected(rows.error());
                }
                for (auto& item : *rows)
                {
                    if (!moving_plan_ids.contains(item.extra))
                    {
                        plan.stays_behind.push_back(std::move(item));
                    }
                }
            }

            // Unbound rows of the old workspace whose text names the repo: tickable.
            std::set<std::string> ticked_ids;
            for (const auto* group : {&plan.ticked_plans, &plan.ticked_memories})
            {
                for (const auto& item : *group)
                {
                    ticked_ids.insert(item.id);
                }
            }
            std::vector<std::string> names{plan.old_name};
            if (plan.root_path != plan.old_name)
            {
                names.push_back(plan.root_path);
            }
            if (plan.old_key.size() >= 3 && plan.old_key != plan.old_name)
            {
                names.push_back(plan.old_key);
            }
            std::set<std::string> optional_seen;
            for (const auto& name : names)
            {
                const std::string pattern = like_anywhere(name);
                auto unbound_plans = read_items(db, "plan",
                                                "SELECT plan_id, title, '' FROM plan WHERE workspace_id = ?1 AND repo_id IS NULL AND "
                                                "(lower(title) LIKE ?2 ESCAPE '!' OR lower(COALESCE(summary, '')) LIKE ?2 ESCAPE '!') ORDER BY plan_id",
                                                {from, pattern});
                auto unbound_memories = read_items(db, "memory",
                                                   "SELECT memory_id, title, '' FROM memory WHERE workspace_id = ?1 AND repo_id IS NULL AND "
                                                   "superseded_by IS NULL AND (lower(title) LIKE ?2 ESCAPE '!' OR lower(body) LIKE ?2 ESCAPE '!') "
                                                   "ORDER BY memory_id",
                                                   {from, pattern});
                if (!unbound_plans || !unbound_memories)
                {
                    return std::unexpected(!unbound_plans ? unbound_plans.error() : unbound_memories.error());
                }
                for (auto* group : {&*unbound_plans, &*unbound_memories})
                {
                    for (auto& item : *group)
                    {
                        if (!ticked_ids.contains(item.id) && optional_seen.insert(item.id).second)
                        {
                            plan.optional.push_back(std::move(item));
                        }
                    }
                }
            }

            auto links = links_of(db, {from, to});
            if (!links)
            {
                return std::unexpected(links.error());
            }
            plan.links = std::move(*links);

            // The repo links that point at the repo: kept as they are (reported only; see MoveRepoPlan). Per link the
            // report carries ONLY the linking workspace's slug:
            // no workspace id, creator or time in a job report.
            if (auto r = each(db,
                              "SELECT COALESCE(w.slug, ''), rl.from_workspace_id FROM repo_link rl "
                              "LEFT JOIN workspace w ON w.workspace_id = rl.from_workspace_id "
                              "WHERE rl.to_repo_id = ?1 ORDER BY w.slug, rl.from_workspace_id",
                              {r_id},
                              [&](const Statement& s) {
                                  if (s.column_int64(1) == to)
                                  {
                                      plan.repo_links_removed.push_back(s.column_text(0)); // the target workspace's own link
                                  }
                                  else
                                  {
                                      plan.repo_links.push_back(s.column_text(0));
                                  }
                              });
                !r)
            {
                return std::unexpected(r.error());
            }
            return plan;
        }

        // One entry per removed repo link: the workspace slug and the why line (only the slug of the link, like repoLinksKept).
        [[nodiscard]] nlohmann::json repo_links_removed_report(const std::vector<std::string>& slugs)
        {
            nlohmann::json out = nlohmann::json::array();
            for (const auto& slug : slugs)
            {
                out.push_back(nlohmann::json{{"workspace", slug}, {"why", "removed: " + slug + " now owns the repo"}});
            }
            return out;
        }

        [[nodiscard]] std::int64_t move_repo_count(const MoveRepoPlan& plan)
        {
            return 1 + static_cast<std::int64_t>(plan.memories.size() + plan.ticked_memories.size() + plan.plans.size() + plan.ticked_plans.size() +
                                                 plan.plan_tasks.size() + plan.plan_questions.size() + plan.loose_tasks.size() +
                                                 plan.loose_questions.size() + plan.sessions.size() + plan.links.size());
        }

        [[nodiscard]] std::string move_repo_point_of_no_return()
        {
            return "No row is deleted except the workspace links listed under linksRemoved: the inverse job (the same job with from and "
                   "to swapped) moves every row back, but it does not restore those links -- link them again by hand.";
        }

        [[nodiscard]] JobDryRun move_repo_report(const MoveRepoParams& params, const MoveRepoPlan& plan)
        {
            nlohmann::json moved = nlohmann::json::array();
            push_capped(moved, row_json("repo", std::to_string(plan.repo_id), plan.old_name, plan.old_name, plan.new_name));
            const auto add = [&](const std::vector<WorkItem>& items, std::string_view label) {
                for (const auto& item : items)
                {
                    auto row = row_json(item.kind, item.id, item.title, params.from, params.to);
                    row["why"] = std::string(label);
                    push_capped(moved, std::move(row));
                }
            };
            add(plan.memories, "bound to the repo");
            add(plan.ticked_memories, "ticked");
            add(plan.plans, "bound to the repo");
            add(plan.ticked_plans, "ticked");
            add(plan.plan_tasks, "its plan moves");
            add(plan.plan_questions, "its plan moves");
            add(plan.loose_tasks, "bound to the repo");
            add(plan.loose_questions, "bound to the repo");
            add(plan.sessions, "scoped to the repo");

            nlohmann::json kept = nlohmann::json::array();
            nlohmann::json optional = nlohmann::json::array();
            for (const auto& item : plan.optional)
            {
                nlohmann::json row{{"row", item.kind}, {"id", item.id}, {"title", item.title},
                                   {"why", "not bound to the repo, its text names it: tick it (take) to move it too"}, {"tickable", true}};
                push_capped(optional, row);
                push_capped(kept, std::move(row));
            }
            nlohmann::json stays = nlohmann::json::array();
            for (const auto& item : plan.stays_behind)
            {
                nlohmann::json row{{"row", item.kind}, {"id", item.id}, {"title", item.title}, {"planId", item.extra},
                                   {"why", "repo pointer kept: its plan stays in \"" + params.from + "\", and a search scoped to \"" + params.from +
                                               "\" hides it once the repo is gone"}};
                push_capped(stays, row);
                push_capped(kept, std::move(row));
            }
            nlohmann::json goals = nlohmann::json::array();
            for (const auto& item : plan.goal_kept)
            {
                push_capped(goals, nlohmann::json{{"planId", item.id}, {"goalId", item.extra},
                                                  {"why", "the goal binding is kept as it is (the goal stays in its workspace)"}});
            }
            const nlohmann::json counts{
                {"memories", plan.memories.size()},          {"tickedMemories", plan.ticked_memories.size()},
                {"plans", plan.plans.size()},                {"tickedPlans", plan.ticked_plans.size()},
                {"planTasks", plan.plan_tasks.size()},       {"planQuestions", plan.plan_questions.size()},
                {"looseTasks", plan.loose_tasks.size()},     {"looseQuestions", plan.loose_questions.size()},
                {"sessions", plan.sessions.size()},          {"linksRemoved", plan.links.size()},
                {"optional", plan.optional.size()},          {"staysBehindWithRepoPointer", plan.stays_behind.size()},
                {"repoLinksKept", plan.repo_links.size()},
                {"repoLinksRemoved", plan.repo_links_removed.size()},
            };
            const std::int64_t expected = move_repo_count(plan);
            const std::string summary = std::format(
                "\"{}\" moves from \"{}\" to \"{}\" as \"{}\": {} memories, {} plan(s) ({} tasks, {} questions), {} loose task(s), "
                "{} loose question(s), {} session(s); {} ticked; {} workspace link(s) removed; {} unbound row(s) name the repo and can be ticked; "
                "{} repo link(s) point at the repo and are kept; {} repo link(s) removed (the new owner's own)",
                plan.old_name, params.from, params.to, plan.new_name, plan.memories.size(), plan.plans.size(), plan.plan_tasks.size(),
                plan.plan_questions.size(), plan.loose_tasks.size(), plan.loose_questions.size(), plan.sessions.size(),
                plan.ticked_plans.size() + plan.ticked_memories.size(), plan.links.size(), plan.optional.size(), plan.repo_links.size(),
                plan.repo_links_removed.size());
            const MoveRepoParams reverse = reversed_move_repo_params(MoveRepoParams{.repo = params.repo, .from = params.from, .to = params.to,
                                                                                    .key = plan.new_key, .take = params.take},
                                                                     plan.old_key);
            nlohmann::json report{
                {"kind", kMoveRepoKind},
                {"repo", plan.old_name},
                {"repoId", plan.repo_id},
                {"rootPath", plan.root_path},
                {"from", params.from},
                {"to", params.to},
                {"oldName", plan.old_name},
                {"newName", plan.new_name},
                {"oldKey", plan.old_key},
                {"key", plan.new_key},
                {"summary", summary},
                {"counts", counts},
                {"moved", std::move(moved)},
                {"kept", std::move(kept)},
                {"collisions", plan.collisions},
                {"optional", std::move(optional)},
                {"staysBehindWithRepoPointer", std::move(stays)},
                {"goalBindingsKept", std::move(goals)},
                {"linksRemoved", plan.links},
                {"linksRule", "every workspace link of \"" + params.from + "\" and of \"" + params.to +
                                  "\" is removed at apply (the repo's reach changes with it); link again afterwards"},
                {"repoLinksKept", plan.repo_links},
                {"repoLinksRule", "repoLinksKept names the workspace of every repo link that points at the repo; each is kept as it is "
                                  "(none is removed, moved or changed); "
                                  "each linking workspace keeps reading the repo's files and symbols in its new workspace"},
                {"repoLinksRemoved", repo_links_removed_report(plan.repo_links_removed)},
                {"repoLinksRemovedRule", "a repo link from \"" + params.to + "\" to the repo would point from a workspace to its own repo "
                                         "and mean nothing: it is removed at apply, named here and in the finished job's report"},
                {"rule", "everything bound to the repo by its number follows it (memories, plans with all their tasks and questions, loose "
                         "tasks and questions, sessions scoped to it); unbound rows stay unless ticked (take); each moved memory, plan, task "
                         "and question gets a trail row and the moved mark; the stored text is never changed"},
                {"afterApply", "the old name \"" + plan.old_name + "\" still resolves (rename_map) and answers \"now called " + plan.new_name +
                                   "\"; a search for the new name also matches text that says the old one"},
                {"pointOfNoReturn", move_repo_point_of_no_return()},
                {"readyToConfirm", plan.not_ready.empty()},
                {"notReady", plan.not_ready},
                {"reverse", nlohmann::json{{"params", nlohmann::json::parse(move_repo_params_json(reverse))},
                                           {"how", "the same job with from and to swapped and the key back; the removed links are not restored"}}},
                {"expectedCount", expected},
            };
            return JobDryRun{.report_json = report.dump(), .expected_count = expected, .repos = {plan.root_path}};
        }

        [[nodiscard]] std::expected<MoveRepoParams, Error> move_params(const JobContext& context)
        {
            return parse_move_repo_params(context.params_json);
        }

        // The (old, new) names this job recorded in rename_map; nullopt before move_repo_row ran.
        [[nodiscard]] std::expected<std::optional<std::pair<std::string, std::string>>, Error> recorded_names(Database& db, std::string_view kind,
                                                                                                              const std::string& job_id)
        {
            std::optional<std::pair<std::string, std::string>> out;
            if (auto r = each(db, "SELECT old_value, new_value FROM rename_map WHERE kind = ?1 AND job_id = ?2 ORDER BY rename_id",
                              {std::string(kind), job_id}, [&out](const Statement& s) { out = {s.column_text(0), s.column_text(1)}; });
                !r)
            {
                return std::unexpected(r.error());
            }
            return out;
        }

        // The ids every later phase needs, after move_repo_row moved the repo.
        struct MovedRepo
        {
            MoveRepoParams params;
            std::int64_t repo_id = 0;
            std::string root_path;
            std::int64_t from_id = 0;
            std::int64_t to_id = 0;
            std::string old_name;
            std::string new_name;
        };

        [[nodiscard]] std::expected<MovedRepo, Error> moved_repo(Database& db, const JobContext& context)
        {
            auto params = move_params(context);
            if (!params)
            {
                return std::unexpected(params.error());
            }
            auto names = recorded_names(db, "repo_name", context.job_id);
            if (!names)
            {
                return std::unexpected(names.error());
            }
            if (!*names)
            {
                return std::unexpected(name_error(kMoveRepo, "this job recorded no rename of the repo; resume it from its first phase"));
            }
            auto resolved = resolve_repo_name(db, (*names)->second);
            auto from_id = live_workspace_id(db, params->from);
            auto to_id = live_workspace_id(db, params->to);
            if (!resolved || !from_id || !to_id)
            {
                return std::unexpected(!resolved ? resolved.error() : !from_id ? from_id.error() : to_id.error());
            }
            if (!*resolved || !*from_id || !*to_id)
            {
                return std::unexpected(name_error(kMoveRepo, "the repo \"" + (*names)->second + "\" or a workspace of the job is gone"));
            }
            return MovedRepo{.params = std::move(*params),
                             .repo_id = (*resolved)->repo_id,
                             .root_path = (*resolved)->root_path,
                             .from_id = **from_id,
                             .to_id = **to_id,
                             .old_name = (*names)->first,
                             .new_name = (*names)->second};
        }

        [[nodiscard]] std::expected<std::optional<std::string>, Error> move_check(Database& db, const JobContext& context, const std::string&)
        {
            auto params = move_params(context);
            if (!params)
            {
                return std::unexpected(params.error());
            }
            auto plan = plan_move_repo(db, *params);
            if (!plan)
            {
                return std::unexpected(plan.error());
            }
            if (!plan->not_ready.empty())
            {
                return std::unexpected(name_error(kMoveRepo, "not ready: " + plan->not_ready.front() + " (nothing was written)"));
            }
            return std::optional<std::string>{};
        }

        [[nodiscard]] std::expected<std::optional<std::string>, Error> move_repo_row(Database& db, const JobContext& context, const std::string&)
        {
            auto params = move_params(context);
            if (!params)
            {
                return std::unexpected(params.error());
            }
            auto names = recorded_names(db, "repo_name", context.job_id);
            if (!names)
            {
                return std::unexpected(names.error());
            }
            if (*names)
            {
                return std::optional<std::string>{}; // done in a batch that committed
            }
            auto plan = plan_move_repo(db, *params);
            if (!plan)
            {
                return std::unexpected(plan.error());
            }
            if (plan->moved_already || !plan->collisions.empty())
            {
                return std::unexpected(name_error(kMoveRepo, plan->moved_already ? "the repo already sits in \"" + params->to + "\" but this job did not move it"
                                                                                 : "the key \"" + plan->new_key + "\" is taken in \"" + params->to + "\""));
            }
            if (auto r = exec(db, "UPDATE repo SET workspace_id = ?1, repo_key = ?2 WHERE repo_id = ?3 AND workspace_id = ?4",
                              {plan->to_id, plan->new_key, plan->repo_id, plan->from_id});
                !r)
            {
                return std::unexpected(r.error());
            }
            if (db.changes() != 1)
            {
                return std::unexpected(name_error(kMoveRepo, "the repo row changed underneath the job; resume it"));
            }
            auto added = add_rename(db, RenameMapEntry{.kind = "repo_name",
                                                       .old_value = plan->old_name,
                                                       .new_value = plan->new_name,
                                                       .workspace_id = plan->to_id,
                                                       .repo_id = plan->repo_id,
                                                       .job_id = context.job_id,
                                                       .created_at = utc_now()});
            if (!added)
            {
                return std::unexpected(added.error());
            }
            return std::optional<std::string>{};
        }

        [[nodiscard]] std::expected<std::optional<std::string>, Error> move_remove_links(Database& db, const JobContext& context, const std::string&)
        {
            auto moved = moved_repo(db, context);
            if (!moved)
            {
                return std::unexpected(moved.error());
            }
            if (auto r = remove_links_of(db, {moved->from_id, moved->to_id}); !r)
            {
                return std::unexpected(r.error());
            }
            // The repo links of other workspaces follow the repo and stay; the one from the target
            // workspace to its own repo means nothing and goes, and the finished job's report names it. Re-running the phase
            // finds no row and records an empty list; it never records a removal that did not happen in this batch.
            std::vector<std::string> removed;
            if (auto r = each(db,
                              "SELECT COALESCE(w.slug, '') FROM repo_link rl LEFT JOIN workspace w ON w.workspace_id = rl.from_workspace_id "
                              "WHERE rl.to_repo_id = ?1 AND rl.from_workspace_id = ?2",
                              {moved->repo_id, moved->to_id}, [&removed](const Statement& s) { removed.push_back(s.column_text(0)); });
                !r)
            {
                return std::unexpected(r.error());
            }
            if (!removed.empty())
            {
                if (auto r = exec(db, "DELETE FROM repo_link WHERE to_repo_id = ?1 AND from_workspace_id = ?2", {moved->repo_id, moved->to_id}); !r)
                {
                    return std::unexpected(r.error());
                }
                if (auto set = set_job_report_section(db, context.job_id, "repoLinksRemoved", repo_links_removed_report(removed).dump()); !set)
                {
                    return std::unexpected(set.error());
                }
            }
            return std::optional<std::string>{};
        }

        // own_transactions: the marks are committed first, then rescope_memories (its own transaction, its own trail
        // row). A crash between the two finds the marks there and the rows still unmoved: the batch runs again whole.
        [[nodiscard]] std::expected<std::optional<std::string>, Error> move_memories(Database& db, const JobContext& context, const std::string& cursor)
        {
            auto moved = moved_repo(db, context);
            if (!moved)
            {
                return std::unexpected(moved.error());
            }
            const std::string limit = " LIMIT " + std::to_string(kNameOpsBatchRows);
            std::vector<std::string> bound;
            if (auto r = each(db, "SELECT memory_id FROM memory WHERE repo_id = ?1 AND (workspace_id IS NULL OR workspace_id <> ?2) ORDER BY memory_id" + limit,
                              {moved->repo_id, moved->to_id}, [&bound](const Statement& s) { bound.push_back(s.column_text(0)); });
                !r)
            {
                return std::unexpected(r.error());
            }
            std::vector<std::string> ticked;
            if (!moved->params.take.empty())
            {
                std::vector<Bind> binds{moved->from_id};
                for (const auto& id : moved->params.take)
                {
                    binds.emplace_back(id);
                }
                if (auto r = each(db,
                                  "SELECT memory_id FROM memory WHERE workspace_id = ?1 AND repo_id IS NULL AND memory_id IN (" +
                                      id_list_sql(moved->params.take, 2) + ") ORDER BY memory_id" + limit,
                                  binds, [&ticked](const Statement& s) { ticked.push_back(s.column_text(0)); });
                    !r)
                {
                    return std::unexpected(r.error());
                }
            }
            if (bound.empty() && ticked.empty())
            {
                return std::optional<std::string>{};
            }
            {
                auto transaction = Transaction::begin(db);
                if (!transaction)
                {
                    return std::unexpected(transaction.error());
                }
                for (const auto* group : {&bound, &ticked})
                {
                    for (const auto& id : *group)
                    {
                        if (auto r = mark_memory(db, id, moved->old_name, moved->new_name, context.job_id); !r)
                        {
                            return std::unexpected(r.error());
                        }
                    }
                }
                if (auto r = transaction->commit(); !r)
                {
                    return std::unexpected(r.error());
                }
            }
            const MemoryRescopeActor actor{.principal_id = std::nullopt, .is_admin = false, .label = "job " + context.job_id};
            if (!bound.empty())
            {
                if (auto r = rescope_memories(db, bound, MemoryRescopeTarget{.workspace_slug = std::nullopt, .repo_root = moved->root_path}, actor); !r)
                {
                    return std::unexpected(r.error());
                }
            }
            if (!ticked.empty())
            {
                if (auto r = rescope_memories(db, ticked, MemoryRescopeTarget{.workspace_slug = moved->params.to, .repo_root = std::nullopt}, actor); !r)
                {
                    return std::unexpected(r.error());
                }
            }
            return std::optional<std::string>(std::to_string(cursor.empty() ? 1 : std::stoll(cursor) + 1));
        }

        // Moves one plan with its tasks, questions and proposals; one trail row each.
        [[nodiscard]] std::expected<void, Error> move_one_plan(Database& db, const MovedRepo& moved, const std::string& plan_id, const std::string& job_id)
        {
            std::vector<std::string> tasks;
            std::vector<std::string> questions;
            if (auto r = each(db, "SELECT task_id FROM task WHERE plan_id = ?1 AND workspace_id = ?2", {plan_id, moved.from_id},
                              [&tasks](const Statement& s) { tasks.push_back(s.column_text(0)); });
                !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = each(db, "SELECT question_id FROM question WHERE plan_id = ?1 AND workspace_id = ?2", {plan_id, moved.from_id},
                              [&questions](const Statement& s) { questions.push_back(s.column_text(0)); });
                !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = mark_work(db, "plan", plan_id, moved.old_name, moved.new_name, job_id); !r)
            {
                return std::unexpected(r.error());
            }
            for (const auto& id : tasks)
            {
                if (auto r = mark_work(db, "task", id, moved.old_name, moved.new_name, job_id); !r)
                {
                    return std::unexpected(r.error());
                }
            }
            for (const auto& id : questions)
            {
                if (auto r = mark_work(db, "question", id, moved.old_name, moved.new_name, job_id); !r)
                {
                    return std::unexpected(r.error());
                }
            }
            for (const auto* sql : {"UPDATE question_proposal SET workspace_id = ?1 WHERE workspace_id = ?2 AND question_id IN "
                                    "(SELECT question_id FROM question WHERE plan_id = ?3 AND workspace_id = ?2)",
                                    "UPDATE task SET workspace_id = ?1 WHERE workspace_id = ?2 AND plan_id = ?3",
                                    "UPDATE question SET workspace_id = ?1 WHERE workspace_id = ?2 AND plan_id = ?3",
                                    "UPDATE plan SET workspace_id = ?1 WHERE workspace_id = ?2 AND plan_id = ?3"})
            {
                if (auto r = exec(db, sql, {moved.to_id, moved.from_id, plan_id}); !r)
                {
                    return std::unexpected(r.error());
                }
            }
            return {};
        }

        [[nodiscard]] std::expected<std::optional<std::string>, Error> move_work(Database& db, const JobContext& context, const std::string& cursor)
        {
            auto moved = moved_repo(db, context);
            if (!moved)
            {
                return std::unexpected(moved.error());
            }
            const std::string limit = " LIMIT " + std::to_string(kNameOpsBatchRows);
            std::vector<Bind> binds{moved->repo_id, moved->from_id};
            for (const auto& id : moved->params.take)
            {
                binds.emplace_back(id);
            }
            std::vector<std::string> plans;
            if (auto r = each(db,
                              "SELECT plan_id FROM plan WHERE workspace_id = ?2 AND (repo_id = ?1 OR (repo_id IS NULL AND plan_id IN (" +
                                  id_list_sql(moved->params.take, 3) + "))) ORDER BY plan_id" + limit,
                              binds, [&plans](const Statement& s) { plans.push_back(s.column_text(0)); });
                !r)
            {
                return std::unexpected(r.error());
            }
            for (const auto& plan_id : plans)
            {
                if (auto r = move_one_plan(db, *moved, plan_id, context.job_id); !r)
                {
                    return std::unexpected(r.error());
                }
            }
            bool full = static_cast<int>(plans.size()) == kNameOpsBatchRows;
            for (const auto& [kind, table, id_column] : std::vector<std::tuple<std::string, std::string, std::string>>{
                     {"task", "task", "task_id"}, {"question", "question", "question_id"}})
            {
                std::vector<std::string> loose;
                if (auto r = each(db,
                                  "SELECT " + id_column + " FROM " + table + " WHERE plan_id IS NULL AND repo_id = ?1 AND workspace_id = ?2 ORDER BY " +
                                      id_column + limit,
                                  {moved->repo_id, moved->from_id}, [&loose](const Statement& s) { loose.push_back(s.column_text(0)); });
                    !r)
                {
                    return std::unexpected(r.error());
                }
                for (const auto& id : loose)
                {
                    if (auto r = mark_work(db, kind, id, moved->old_name, moved->new_name, context.job_id); !r)
                    {
                        return std::unexpected(r.error());
                    }
                    if (kind == "question")
                    {
                        if (auto r = exec(db, "UPDATE question_proposal SET workspace_id = ?1 WHERE workspace_id = ?2 AND question_id = ?3",
                                          {moved->to_id, moved->from_id, id});
                            !r)
                        {
                            return std::unexpected(r.error());
                        }
                    }
                    if (auto r = exec(db, "UPDATE " + table + " SET workspace_id = ?1 WHERE workspace_id = ?2 AND " + id_column + " = ?3",
                                      {moved->to_id, moved->from_id, id});
                        !r)
                    {
                        return std::unexpected(r.error());
                    }
                }
                full = full || static_cast<int>(loose.size()) == kNameOpsBatchRows;
            }
            if (!full)
            {
                return std::optional<std::string>{};
            }
            return std::optional<std::string>(std::to_string(cursor.empty() ? 1 : std::stoll(cursor) + 1));
        }

        [[nodiscard]] std::expected<std::optional<std::string>, Error> move_sessions(Database& db, const JobContext& context, const std::string&)
        {
            auto moved = moved_repo(db, context);
            if (!moved)
            {
                return std::unexpected(moved.error());
            }
            if (auto r = exec(db, "UPDATE agent_session SET workspace_id = ?1 WHERE scope_repo_id = ?2 AND workspace_id = ?3",
                              {moved->to_id, moved->repo_id, moved->from_id});
                !r)
            {
                return std::unexpected(r.error());
            }
            return std::optional<std::string>{};
        }

        [[nodiscard]] std::expected<std::optional<std::string>, Error> move_verify(Database& db, const JobContext& context, const std::string&)
        {
            auto moved = moved_repo(db, context);
            if (!moved)
            {
                return std::unexpected(moved.error());
            }
            std::vector<std::string> problems;
            const auto expect_zero = [&](std::string_view what, std::string_view sql, const std::vector<Bind>& binds) -> std::expected<void, Error> {
                auto n = count(db, sql, binds);
                if (!n)
                {
                    return std::unexpected(n.error());
                }
                if (*n != 0)
                {
                    problems.push_back(std::to_string(*n) + " " + std::string(what));
                }
                return {};
            };
            const std::int64_t r_id = moved->repo_id;
            const std::int64_t from = moved->from_id;
            const std::int64_t to = moved->to_id;
            for (const auto& [what, sql, binds] : std::vector<std::tuple<std::string, std::string, std::vector<Bind>>>{
                     {"repo row(s) not in the target", "SELECT COUNT(*) FROM repo WHERE repo_id = ?1 AND (workspace_id IS NULL OR workspace_id <> ?2)", {r_id, to}},
                     {"bound memorie(s) not moved", "SELECT COUNT(*) FROM memory WHERE repo_id = ?1 AND (workspace_id IS NULL OR workspace_id <> ?2)", {r_id, to}},
                     {"bound plan(s) not moved", "SELECT COUNT(*) FROM plan WHERE repo_id = ?1 AND workspace_id = ?2", {r_id, from}},
                     {"loose task(s) not moved", "SELECT COUNT(*) FROM task WHERE plan_id IS NULL AND repo_id = ?1 AND workspace_id = ?2", {r_id, from}},
                     {"loose question(s) not moved", "SELECT COUNT(*) FROM question WHERE plan_id IS NULL AND repo_id = ?1 AND workspace_id = ?2", {r_id, from}},
                     {"task(s) left behind by a moved plan",
                      "SELECT COUNT(*) FROM task t JOIN plan p ON p.plan_id = t.plan_id WHERE p.workspace_id = ?2 AND t.workspace_id = ?1",
                      {from, to}},
                     {"scoped session(s) not moved", "SELECT COUNT(*) FROM agent_session WHERE scope_repo_id = ?1 AND workspace_id = ?2", {r_id, from}}})
            {
                if (auto r = expect_zero(what, sql, binds); !r)
                {
                    return std::unexpected(r.error());
                }
            }
            auto old_resolves = resolve_repo_name(db, moved->old_name);
            if (!old_resolves)
            {
                return std::unexpected(old_resolves.error());
            }
            if (!*old_resolves || (*old_resolves)->repo_id != r_id || (*old_resolves)->note.empty())
            {
                problems.push_back("the old name \"" + moved->old_name + "\" does not resolve to the repo with its note");
            }
            if (!problems.empty())
            {
                std::string text;
                for (const auto& p : problems)
                {
                    text += (text.empty() ? "" : "; ") + p;
                }
                return std::unexpected(name_error(kMoveRepo, "verify: " + text + "; resume the job"));
            }
            return std::optional<std::string>{};
        }

        // ============================================================================================================
        // rename_workspace
        // ============================================================================================================

        constexpr std::string_view kRenameWorkspace = "rename_workspace";

        struct RenamePlan
        {
            std::int64_t workspace_id = 0;
            bool renamed_already = false;
            std::string label;
            std::vector<std::pair<std::string, std::string>> repos; // old name -> new name
            std::vector<WorkItem> memories;
            std::vector<WorkItem> plans;
            std::vector<WorkItem> tasks;
            std::vector<WorkItem> questions;
            std::vector<WorkItem> running_sessions;
            std::map<std::string, std::int64_t> doc_path_roots; // first segment of plan.doc_path -> plans
            nlohmann::json links = nlohmann::json::array();
            nlohmann::json collisions = nlohmann::json::array();
            nlohmann::json folders; // move_root's report, or null
            std::int64_t folders_count = 0;
            std::vector<std::string> owner_steps;
            std::vector<std::string> not_ready;
        };

        [[nodiscard]] std::expected<RenamePlan, Error> plan_rename_workspace(Database& db, const RenameWorkspaceParams& params)
        {
            RenamePlan plan;
            auto from_id = live_workspace_id(db, params.from);
            auto to_id = live_workspace_id(db, params.to);
            if (!from_id || !to_id)
            {
                return std::unexpected(!from_id ? from_id.error() : to_id.error());
            }
            if (*from_id)
            {
                plan.workspace_id = **from_id;
                if (*to_id)
                {
                    plan.collisions.push_back(nlohmann::json{{"slug", params.to}, {"workspaceId", **to_id},
                                                             {"why", "another workspace already has the slug \"" + params.to + "\""}});
                    plan.not_ready.push_back("the slug \"" + params.to + "\" is taken (see collisions)");
                }
            }
            else if (*to_id)
            {
                plan.workspace_id = **to_id; // a resumed job: the slug moved already
                plan.renamed_already = true;
            }
            else
            {
                return std::unexpected(name_error(kRenameWorkspace, "no workspace has the slug \"" + params.from + "\""));
            }
            const std::int64_t w = plan.workspace_id;
            if (auto r = each(db, "SELECT COALESCE(label, '') FROM workspace WHERE workspace_id = ?1", {w},
                              [&plan](const Statement& s) { plan.label = s.column_text(0); });
                !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = each(db, "SELECT root_path, repo_key FROM repo WHERE workspace_id = ?1 ORDER BY repo_id", {w},
                              [&](const Statement& s) {
                                  const std::string key = s.column_is_null(1) ? derived_repo_key(s.column_text(0)) : s.column_text(1);
                                  plan.repos.emplace_back(params.from + "/" + key, params.to + "/" + key);
                              });
                !r)
            {
                return std::unexpected(r.error());
            }
            auto memories = read_items(db, "memory", "SELECT memory_id, title, '' FROM memory WHERE workspace_id = ?1 ORDER BY memory_id", {w});
            auto plans = read_items(db, "plan", "SELECT plan_id, title, COALESCE(doc_path, '') FROM plan WHERE workspace_id = ?1 ORDER BY plan_id", {w});
            auto tasks = read_items(db, "task", "SELECT task_id, title, '' FROM task WHERE workspace_id = ?1 ORDER BY task_id", {w});
            auto questions = read_items(db, "question", "SELECT question_id, title, '' FROM question WHERE workspace_id = ?1 ORDER BY question_id", {w});
            auto running = read_items(db, "session",
                                      "SELECT session_id, title, status FROM agent_session WHERE workspace_id = ?1 AND status = 'running' ORDER BY session_id",
                                      {w});
            if (!memories || !plans || !tasks || !questions || !running)
            {
                return std::unexpected(!memories ? memories.error()
                                                 : !plans ? plans.error() : !tasks ? tasks.error() : !questions ? questions.error() : running.error());
            }
            plan.memories = std::move(*memories);
            plan.plans = std::move(*plans);
            plan.tasks = std::move(*tasks);
            plan.questions = std::move(*questions);
            plan.running_sessions = std::move(*running);
            for (const auto& item : plan.plans)
            {
                if (item.extra.empty())
                {
                    continue;
                }
                std::string root = item.extra;
                std::replace(root.begin(), root.end(), '\\', '/');
                root = root.substr(0, root.find('/'));
                ++plan.doc_path_roots[root];
            }
            auto links = links_of(db, {w});
            if (!links)
            {
                return std::unexpected(links.error());
            }
            plan.links = std::move(*links);

            if (params.folders)
            {
                auto folders = move_root_dry_run(db, *params.folders);
                if (!folders)
                {
                    return std::unexpected(folders.error());
                }
                plan.folders = nlohmann::json::parse(folders->report_json, nullptr, false);
                plan.folders_count = folders->expected_count;
                if (plan.folders.is_object())
                {
                    for (const auto& step : plan.folders.value("ownerSteps", nlohmann::json::array()))
                    {
                        if (step.is_string())
                        {
                            plan.owner_steps.push_back(step.get<std::string>());
                        }
                    }
                    for (const auto& reason : plan.folders.value("notReady", nlohmann::json::array()))
                    {
                        if (reason.is_string())
                        {
                            plan.not_ready.push_back("folders: " + reason.get<std::string>());
                        }
                    }
                }
                if (!plan.running_sessions.empty())
                {
                    std::string ids;
                    for (const auto& item : plan.running_sessions)
                    {
                        ids += (ids.empty() ? "" : ", ") + item.id;
                    }
                    plan.not_ready.push_back("every session of the workspace must be stopped before its folders are renamed: " +
                                             std::to_string(plan.running_sessions.size()) + " running (" + ids + ")");
                }
            }
            return plan;
        }

        [[nodiscard]] std::int64_t rename_count(const RenamePlan& plan)
        {
            return 1 + static_cast<std::int64_t>(plan.repos.size() + plan.memories.size() + plan.plans.size() + plan.tasks.size() +
                                                 plan.questions.size() + plan.links.size()) +
                   plan.folders_count;
        }

        [[nodiscard]] JobDryRun rename_report(const RenameWorkspaceParams& params, const RenamePlan& plan)
        {
            nlohmann::json moved = nlohmann::json::array();
            push_capped(moved, row_json("workspace", std::to_string(plan.workspace_id), plan.label, params.from, params.to));
            for (const auto& [old_name, new_name] : plan.repos)
            {
                push_capped(moved, row_json("repo", old_name, old_name, old_name, new_name));
            }
            for (const auto* group : {&plan.memories, &plan.plans, &plan.tasks, &plan.questions})
            {
                for (const auto& item : *group)
                {
                    auto row = row_json(item.kind, item.id, item.title, params.from, params.to);
                    row["why"] = "trail row and moved mark; the text is not changed";
                    push_capped(moved, std::move(row));
                }
            }
            // What keeps the old text and still works through rename_map.
            nlohmann::json kept = nlohmann::json::array({
                nlohmann::json{{"row", "hook inputs"}, {"where", "the generated hook commands (KaarneInitHooks)"},
                               {"why", "they name the workspace \"" + params.from + "\"; it resolves through the map; run kaarne setup to rewrite them"}},
                nlohmann::json{{"row", "CLAUDE.md section"}, {"where", "the Kaarne section in each checkout's CLAUDE.md (workspace=\"" + params.from + "\")"},
                               {"why", "it resolves through the map; run kaarne setup to rewrite it"}},
                nlohmann::json{{"row", "index.json link strings"}, {"where", ".kaarne/index.json links of the workspace's repos"},
                               {"why", "\"" + params.from + "/<key>\" resolves through the map (repo names follow the slug)"}},
                nlohmann::json{{"row", "frozen prompt snapshots"}, {"where", "launch briefs and system prompts of past sessions"},
                               {"why", "never rewritten; a name in them resolves through the map"}},
            });
            for (const auto& [root, plans] : plan.doc_path_roots)
            {
                kept.push_back(nlohmann::json{{"row", "plan docPath"}, {"where", root + "/... (" + std::to_string(plans) + " plan(s))"},
                                              {"why", "a path into the vault, not a Kaarne name: kept; if you rename that folder, the plans still "
                                                      "point at the old path"}});
            }
            nlohmann::json running = nlohmann::json::array();
            for (const auto& item : plan.running_sessions)
            {
                running.push_back(nlohmann::json{{"sessionId", item.id}, {"title", item.title}});
            }
            const nlohmann::json counts{{"repos", plan.repos.size()},         {"memories", plan.memories.size()}, {"plans", plan.plans.size()},
                                        {"tasks", plan.tasks.size()},         {"questions", plan.questions.size()}, {"linksRemoved", plan.links.size()},
                                        {"runningSessions", plan.running_sessions.size()}, {"folders", plan.folders_count}};
            const std::int64_t expected = rename_count(plan);
            const std::string summary = std::format(
                "workspace \"{}\" is renamed to \"{}\" in place: {} repo name(s) follow, {} memories, {} plans, {} tasks and {} questions get the "
                "moved mark; {} workspace link(s) removed{}; then run kaarne setup",
                params.from, params.to, plan.repos.size(), plan.memories.size(), plan.plans.size(), plan.tasks.size(), plan.questions.size(),
                plan.links.size(), params.folders ? "; folders move as listed under folders" : "");
            const RenameWorkspaceParams reverse = reversed_rename_workspace_params(params);
            nlohmann::json manual = nlohmann::json::array({"run kaarne setup in every checkout of the workspace (hooks, CLAUDE.md, .mcp.json)",
                                                           "link the workspace again where a link was removed (linksRemoved)"});
            nlohmann::json report{
                {"kind", kRenameWorkspaceKind},
                {"from", params.from},
                {"to", params.to},
                {"workspaceId", plan.workspace_id},
                {"label", params.label.empty() ? plan.label : params.label},
                {"summary", summary},
                {"counts", counts},
                {"moved", std::move(moved)},
                {"kept", std::move(kept)},
                {"collisions", plan.collisions},
                {"linksRemoved", plan.links},
                {"linksRule", "every workspace link from or to \"" + params.from + "\" is removed at apply; link again afterwards"},
                {"runningSessions", std::move(running)},
                {"folders", params.folders ? plan.folders : nlohmann::json(nullptr)},
                {"ownerSteps", plan.owner_steps},
                {"manualSteps", std::move(manual)},
                {"rule", "the rename is in place: one workspace, the same id, its repos read \"" + params.to +
                             "/<key>\"; nothing is copied; the old slug and the old repo names resolve and answer \"now called ...\"; every "
                             "memory, plan, task and question gets a trail row and the moved mark; the stored text is never changed"},
                {"afterApply", "run kaarne setup"},
                {"pointOfNoReturn", "No row is deleted except the workspace links listed under linksRemoved: the inverse job (the same job with "
                                    "from and to swapped) renames everything back, but it does not restore those links -- link them again by hand."},
                {"readyToConfirm", plan.not_ready.empty()},
                {"notReady", plan.not_ready},
                {"reverse", nlohmann::json{{"params", nlohmann::json::parse(rename_workspace_params_json(reverse))},
                                           {"how", "the same job with from and to swapped (folders reversed); the removed links are not restored"}}},
                {"expectedCount", expected},
            };
            std::vector<std::string> repos;
            for (const auto& [old_name, new_name] : plan.repos)
            {
                repos.push_back(old_name);
            }
            return JobDryRun{.report_json = report.dump(), .expected_count = expected, .repos = std::move(repos)};
        }

        [[nodiscard]] std::expected<RenameWorkspaceParams, Error> rename_params(const JobContext& context)
        {
            return parse_rename_workspace_params(context.params_json);
        }

        // The workspace id once rename_slug ran (this job's rename_map row).
        [[nodiscard]] std::expected<std::int64_t, Error> renamed_workspace_id(Database& db, const JobContext& context)
        {
            std::optional<std::int64_t> out;
            if (auto r = each(db, "SELECT workspace_id FROM rename_map WHERE kind = 'workspace_slug' AND job_id = ?1 ORDER BY rename_id",
                              {context.job_id}, [&out](const Statement& s) { out = s.column_int64(0); });
                !r)
            {
                return std::unexpected(r.error());
            }
            if (!out)
            {
                return std::unexpected(name_error(kRenameWorkspace, "this job recorded no slug rename; resume it from its first phase"));
            }
            return *out;
        }

        [[nodiscard]] std::expected<std::optional<std::string>, Error> rename_check(Database& db, const JobContext& context, const std::string&)
        {
            auto params = rename_params(context);
            if (!params)
            {
                return std::unexpected(params.error());
            }
            auto plan = plan_rename_workspace(db, *params);
            if (!plan)
            {
                return std::unexpected(plan.error());
            }
            if (!plan->not_ready.empty())
            {
                return std::unexpected(name_error(kRenameWorkspace, "not ready: " + plan->not_ready.front() + " (nothing was written)"));
            }
            return std::optional<std::string>{};
        }

        [[nodiscard]] std::expected<std::optional<std::string>, Error> rename_slug(Database& db, const JobContext& context, const std::string&)
        {
            auto params = rename_params(context);
            if (!params)
            {
                return std::unexpected(params.error());
            }
            auto names = recorded_names(db, "workspace_slug", context.job_id);
            if (!names)
            {
                return std::unexpected(names.error());
            }
            if (*names)
            {
                return std::optional<std::string>{};
            }
            auto from_id = live_workspace_id(db, params->from);
            auto to_id = live_workspace_id(db, params->to);
            if (!from_id || !to_id)
            {
                return std::unexpected(!from_id ? from_id.error() : to_id.error());
            }
            if (!*from_id || *to_id)
            {
                return std::unexpected(name_error(kRenameWorkspace, !*from_id ? "no workspace has the slug \"" + params->from + "\""
                                                                              : "the slug \"" + params->to + "\" is taken"));
            }
            if (auto r = exec(db, "UPDATE workspace SET slug = ?1, label = CASE WHEN ?2 = '' THEN label ELSE ?2 END WHERE workspace_id = ?3 AND slug = ?4",
                              {params->to, params->label, **from_id, params->from});
                !r)
            {
                return std::unexpected(r.error());
            }
            auto added = add_rename(db, RenameMapEntry{.kind = "workspace_slug",
                                                       .old_value = params->from,
                                                       .new_value = params->to,
                                                       .workspace_id = **from_id,
                                                       .repo_id = std::nullopt,
                                                       .job_id = context.job_id,
                                                       .created_at = utc_now()});
            if (!added)
            {
                return std::unexpected(added.error());
            }
            return std::optional<std::string>{};
        }

        [[nodiscard]] std::expected<std::optional<std::string>, Error> rename_remove_links(Database& db, const JobContext& context, const std::string&)
        {
            auto w = renamed_workspace_id(db, context);
            if (!w)
            {
                return std::unexpected(w.error());
            }
            if (auto r = remove_links_of(db, {*w}); !r)
            {
                return std::unexpected(r.error());
            }
            return std::optional<std::string>{};
        }

        // One marking phase over one table: rows of the workspace after `cursor` (id order), a batch at a time.
        [[nodiscard]] JobPhase mark_phase(std::string name, std::string kind, std::string table, std::string id_column)
        {
            return JobPhase{
                .name = std::move(name),
                .writes = true,
                .run_batch = [kind, table, id_column](Database& db, const JobContext& context,
                                                      const std::string& cursor) -> std::expected<std::optional<std::string>, Error> {
                    auto params = rename_params(context);
                    if (!params)
                    {
                        return std::unexpected(params.error());
                    }
                    auto w = renamed_workspace_id(db, context);
                    if (!w)
                    {
                        return std::unexpected(w.error());
                    }
                    std::vector<std::string> ids;
                    if (auto r = each(db,
                                      "SELECT " + id_column + " FROM " + table + " WHERE workspace_id = ?1 AND " + id_column + " > ?2 ORDER BY " +
                                          id_column + " LIMIT " + std::to_string(kNameOpsBatchRows),
                                      {*w, cursor}, [&ids](const Statement& s) { ids.push_back(s.column_text(0)); });
                        !r)
                    {
                        return std::unexpected(r.error());
                    }
                    for (const auto& id : ids)
                    {
                        auto marked = kind == "memory" ? mark_memory(db, id, params->from, params->to, context.job_id)
                                                       : mark_work(db, kind, id, params->from, params->to, context.job_id);
                        if (!marked)
                        {
                            return std::unexpected(marked.error());
                        }
                    }
                    if (static_cast<int>(ids.size()) < kNameOpsBatchRows)
                    {
                        return std::optional<std::string>{};
                    }
                    return std::optional<std::string>(ids.back());
                },
            };
        }

        // The move_root phase, run on the job's nested `folders` params (a no-op without them).
        [[nodiscard]] JobPhase folder_phase(const JobPhase& inner)
        {
            JobPhase phase = inner;
            phase.name = "folders_" + inner.name;
            phase.run_batch = [run = inner.run_batch](Database& db, const JobContext& context,
                                                      const std::string& cursor) -> std::expected<std::optional<std::string>, Error> {
                auto params = rename_params(context);
                if (!params)
                {
                    return std::unexpected(params.error());
                }
                if (!params->folders)
                {
                    return std::optional<std::string>{};
                }
                return run(db, JobContext{.job_id = context.job_id, .params_json = move_root_params_json(*params->folders)}, cursor);
            };
            return phase;
        }

        [[nodiscard]] std::expected<std::optional<std::string>, Error> rename_verify(Database& db, const JobContext& context, const std::string&)
        {
            auto params = rename_params(context);
            if (!params)
            {
                return std::unexpected(params.error());
            }
            auto w = renamed_workspace_id(db, context);
            if (!w)
            {
                return std::unexpected(w.error());
            }
            std::vector<std::string> problems;
            auto slug = workspace_slug_of(db, *w);
            if (!slug)
            {
                return std::unexpected(slug.error());
            }
            if (*slug != params->to)
            {
                problems.push_back("the workspace reads \"" + *slug + "\", not \"" + params->to + "\"");
            }
            auto old_slug = resolve_workspace_slug(db, params->from);
            if (!old_slug)
            {
                return std::unexpected(old_slug.error());
            }
            if (!*old_slug || (*old_slug)->workspace_id != *w || !(*old_slug)->renamed)
            {
                problems.push_back("the old slug \"" + params->from + "\" does not resolve to the workspace with its note");
            }
            std::vector<std::string> keys;
            if (auto r = each(db, "SELECT root_path, repo_key FROM repo WHERE workspace_id = ?1", {*w},
                              [&keys](const Statement& s) { keys.push_back(s.column_is_null(1) ? derived_repo_key(s.column_text(0)) : s.column_text(1)); });
                !r)
            {
                return std::unexpected(r.error());
            }
            for (const auto& key : keys)
            {
                auto old_name = resolve_repo_name(db, params->from + "/" + key);
                if (!old_name)
                {
                    return std::unexpected(old_name.error());
                }
                if (!*old_name || (*old_name)->live_name != params->to + "/" + key)
                {
                    problems.push_back("the old repo name \"" + params->from + "/" + key + "\" does not resolve");
                }
            }
            const std::string like = "%" + job_suffix(context.job_id);
            for (const auto& [what, sql] : std::vector<std::pair<std::string, std::string>>{
                     {"memorie(s) without the mark",
                      "SELECT COUNT(*) FROM memory m WHERE m.workspace_id = ?1 AND NOT EXISTS (SELECT 1 FROM memory_link l WHERE l.memory_id = "
                      "m.memory_id AND l.target_kind = 'moved' AND l.target_id LIKE ?2)"},
                     {"plan(s) without the mark", "SELECT COUNT(*) FROM plan p WHERE p.workspace_id = ?1 AND NOT EXISTS (SELECT 1 FROM work_edit_history h "
                                                  "WHERE h.entity_kind = 'plan' AND h.entity_id = p.plan_id AND h.field_name = 'moved' AND h.reason LIKE ?2)"},
                     {"task(s) without the mark", "SELECT COUNT(*) FROM task t WHERE t.workspace_id = ?1 AND NOT EXISTS (SELECT 1 FROM work_edit_history h "
                                                  "WHERE h.entity_kind = 'task' AND h.entity_id = t.task_id AND h.field_name = 'moved' AND h.reason LIKE ?2)"},
                     {"question(s) without the mark",
                      "SELECT COUNT(*) FROM question q WHERE q.workspace_id = ?1 AND NOT EXISTS (SELECT 1 FROM work_edit_history h WHERE h.entity_kind = "
                      "'question' AND h.entity_id = q.question_id AND h.field_name = 'moved' AND h.reason LIKE ?2)"}})
            {
                // The job id carries no LIKE wildcard but '_' (job_<hex>): '_' matches itself too, so the pattern is exact enough.
                auto n = count(db, sql, {*w, like});
                if (!n)
                {
                    return std::unexpected(n.error());
                }
                if (*n != 0)
                {
                    problems.push_back(std::to_string(*n) + " " + what);
                }
            }
            if (!problems.empty())
            {
                std::string text;
                for (const auto& p : problems)
                {
                    text += (text.empty() ? "" : "; ") + p;
                }
                return std::unexpected(name_error(kRenameWorkspace, "verify: " + text + "; resume the job"));
            }
            return std::optional<std::string>{};
        }

        // The confirm gate shared by both kinds (move_root's shape): the first dry run always stores its report;
        // the one a confirm runs again refuses while the report says notReady.
        [[nodiscard]] std::expected<void, Error> gate(Database& db, const JobContext& context, const JobDryRun& dry, std::string_view kind)
        {
            const auto report = nlohmann::json::parse(dry.report_json, nullptr, false);
            if (report.is_discarded() || report.value("readyToConfirm", true))
            {
                return {};
            }
            auto row = get_job(db, context.job_id);
            if (!row)
            {
                return std::unexpected(row.error());
            }
            if (*row && (*row)->status == "awaiting_confirmation")
            {
                std::string reasons;
                for (const auto& reason : report.value("notReady", nlohmann::json::array()))
                {
                    reasons += (reasons.empty() ? "" : "; ") + (reason.is_string() ? reason.get<std::string>() : reason.dump());
                }
                return std::unexpected(name_error(kind, "not ready to confirm: " + reasons));
            }
            return {};
        }

        [[nodiscard]] std::vector<std::string> words_of(std::string_view text)
        {
            return split_query_words(text);
        }

        [[nodiscard]] std::string join_words(const std::vector<std::string>& words)
        {
            std::string out;
            for (const auto& word : words)
            {
                out += (out.empty() ? "" : " ") + lower(word);
            }
            return out;
        }
    } // namespace

    // ---- params ---------------------------------------------------------------------------------------------------

    std::string move_repo_params_json(const MoveRepoParams& params)
    {
        return nlohmann::json{{"repo", params.repo}, {"from", params.from}, {"to", params.to}, {"key", params.key}, {"take", params.take}}.dump();
    }

    std::expected<MoveRepoParams, Error> parse_move_repo_params(std::string_view params_json)
    {
        const auto json = nlohmann::json::parse(params_json, nullptr, false);
        if (json.is_discarded() || !json.is_object())
        {
            return std::unexpected(name_error(kMoveRepo, "params are not a JSON object"));
        }
        const auto text = [&json](const char* key) {
            return json.contains(key) && json[key].is_string() ? json[key].get<std::string>() : std::string{};
        };
        MoveRepoParams params{.repo = text("repo"), .from = text("from"), .to = text("to"), .key = text("key")};
        if (json.contains("take") && json["take"].is_array())
        {
            for (const auto& id : json["take"])
            {
                if (!id.is_string() || id.get<std::string>().empty())
                {
                    return std::unexpected(name_error(kMoveRepo, "`take` lists row ids (strings)"));
                }
                params.take.push_back(id.get<std::string>());
            }
        }
        if (params.repo.empty())
        {
            return std::unexpected(name_error(kMoveRepo, "`repo` (the repo's name) is required"));
        }
        if (!is_valid_slug(params.from) || !is_valid_slug(params.to))
        {
            return std::unexpected(name_error(kMoveRepo, "`from` and `to` must be workspace slugs (got \"" + params.from + "\" -> \"" + params.to + "\")"));
        }
        if (params.from == params.to)
        {
            return std::unexpected(name_error(kMoveRepo, "`from` and `to` are the same workspace"));
        }
        if (!params.key.empty() && !is_valid_slug(params.key))
        {
            return std::unexpected(name_error(kMoveRepo, "the key \"" + params.key + "\" must match ^[a-z0-9][a-z0-9-]*$"));
        }
        return params;
    }

    MoveRepoParams reversed_move_repo_params(const MoveRepoParams& params, std::string_view old_key)
    {
        const std::string new_key = params.key.empty() ? std::string(old_key) : params.key;
        return MoveRepoParams{.repo = params.to + "/" + new_key, .from = params.to, .to = params.from, .key = std::string(old_key), .take = params.take};
    }

    std::string rename_workspace_params_json(const RenameWorkspaceParams& params)
    {
        nlohmann::json json{{"from", params.from}, {"to", params.to}, {"label", params.label}};
        if (params.folders)
        {
            json["folders"] = nlohmann::json::parse(move_root_params_json(*params.folders));
        }
        return json.dump();
    }

    std::expected<RenameWorkspaceParams, Error> parse_rename_workspace_params(std::string_view params_json)
    {
        const auto json = nlohmann::json::parse(params_json, nullptr, false);
        if (json.is_discarded() || !json.is_object())
        {
            return std::unexpected(name_error(kRenameWorkspace, "params are not a JSON object"));
        }
        const auto text = [&json](const char* key) {
            return json.contains(key) && json[key].is_string() ? json[key].get<std::string>() : std::string{};
        };
        RenameWorkspaceParams params{.from = text("from"), .to = text("to"), .label = text("label")};
        if (!is_valid_slug(params.from) || !is_valid_slug(params.to))
        {
            return std::unexpected(
                name_error(kRenameWorkspace, "`from` and `to` must be workspace slugs (got \"" + params.from + "\" -> \"" + params.to + "\")"));
        }
        if (params.from == params.to)
        {
            return std::unexpected(name_error(kRenameWorkspace, "`from` and `to` are the same slug"));
        }
        if (json.contains("folders") && !json["folders"].is_null())
        {
            auto folders = parse_move_root_params(json["folders"].dump());
            if (!folders)
            {
                return std::unexpected(name_error(kRenameWorkspace, "folders: " + folders.error().message));
            }
            params.folders = std::move(*folders);
        }
        return params;
    }

    RenameWorkspaceParams reversed_rename_workspace_params(const RenameWorkspaceParams& params)
    {
        RenameWorkspaceParams out{.from = params.to, .to = params.from, .label = {}};
        if (params.folders)
        {
            out.folders = reversed_move_root_params(*params.folders);
        }
        return out;
    }

    // ---- dry runs and kinds ----------------------------------------------------------------------------------------

    std::expected<JobDryRun, Error> move_repo_dry_run(Database& db, const MoveRepoParams& params)
    {
        auto plan = plan_move_repo(db, params);
        if (!plan)
        {
            return std::unexpected(plan.error());
        }
        return move_repo_report(params, *plan);
    }

    std::expected<JobDryRun, Error> rename_workspace_dry_run(Database& db, const RenameWorkspaceParams& params)
    {
        auto plan = plan_rename_workspace(db, params);
        if (!plan)
        {
            return std::unexpected(plan.error());
        }
        return rename_report(params, *plan);
    }

    JobKind move_repo_job_kind()
    {
        JobKind kind;
        kind.kind = std::string(kMoveRepoKind);
        kind.dry_run = [](Database& db, const JobContext& context) -> std::expected<JobDryRun, Error> {
            auto params = move_params(context);
            if (!params)
            {
                return std::unexpected(params.error());
            }
            auto dry = move_repo_dry_run(db, *params);
            if (!dry)
            {
                return std::unexpected(dry.error());
            }
            if (auto gated = gate(db, context, *dry, kMoveRepo); !gated)
            {
                return std::unexpected(gated.error());
            }
            return dry;
        };
        kind.phases.push_back(JobPhase{.name = "check", .writes = false, .run_batch = move_check});
        kind.phases.push_back(JobPhase{.name = "move_repo_row", .writes = true, .run_batch = move_repo_row});
        kind.phases.push_back(JobPhase{.name = "remove_links", .writes = true, .run_batch = move_remove_links});
        kind.phases.push_back(JobPhase{.name = "move_memories", .writes = true, .run_batch = move_memories, .own_transactions = true});
        kind.phases.push_back(JobPhase{.name = "move_work", .writes = true, .run_batch = move_work});
        kind.phases.push_back(JobPhase{.name = "move_sessions", .writes = true, .run_batch = move_sessions});
        kind.phases.push_back(JobPhase{.name = "verify", .writes = false, .run_batch = move_verify});
        return kind;
    }

    JobKind rename_workspace_job_kind()
    {
        JobKind kind;
        kind.kind = std::string(kRenameWorkspaceKind);
        kind.dry_run = [](Database& db, const JobContext& context) -> std::expected<JobDryRun, Error> {
            auto params = rename_params(context);
            if (!params)
            {
                return std::unexpected(params.error());
            }
            auto dry = rename_workspace_dry_run(db, *params);
            if (!dry)
            {
                return std::unexpected(dry.error());
            }
            if (auto gated = gate(db, context, *dry, kRenameWorkspace); !gated)
            {
                return std::unexpected(gated.error());
            }
            return dry;
        };
        kind.phases.push_back(JobPhase{.name = "check", .writes = false, .run_batch = rename_check});
        kind.phases.push_back(JobPhase{.name = "rename_slug", .writes = true, .run_batch = rename_slug});
        kind.phases.push_back(JobPhase{.name = "remove_links", .writes = true, .run_batch = rename_remove_links});
        kind.phases.push_back(mark_phase("mark_memories", "memory", "memory", "memory_id"));
        kind.phases.push_back(mark_phase("mark_plans", "plan", "plan", "plan_id"));
        kind.phases.push_back(mark_phase("mark_tasks", "task", "task", "task_id"));
        kind.phases.push_back(mark_phase("mark_questions", "question", "question", "question_id"));
        for (const auto& inner : move_root_job_kind().phases)
        {
            kind.phases.push_back(folder_phase(inner));
        }
        kind.phases.push_back(JobPhase{.name = "verify", .writes = false, .run_batch = rename_verify});
        return kind;
    }

    // ---- the moved mark ----------------------------------------------------------------------------------------------

    std::expected<std::optional<MovedMark>, Error> latest_moved_mark(Database& db, std::string_view entity_kind, std::string_view entity_id)
    {
        std::optional<MovedMark> out;
        if (entity_kind == "memory")
        {
            if (auto r = each(db,
                              "SELECT target_id FROM memory_link WHERE memory_id = ?1 AND target_kind = 'moved' AND relation = 'moved' "
                              "ORDER BY {SEQ} DESC LIMIT 1",
                              {std::string(entity_id)},
                              [&out](const Statement& s) {
                                  // "<when>|<from>-><to>|job <id>"
                                  const std::string text = s.column_text(0);
                                  const auto first = text.find('|');
                                  const auto last = text.rfind("|job ");
                                  if (first == std::string::npos || last == std::string::npos || last <= first)
                                  {
                                      return;
                                  }
                                  auto names = split_arrow(std::string_view(text).substr(first + 1, last - first - 1));
                                  if (names)
                                  {
                                      out = MovedMark{.from = names->first, .to = names->second, .at = text.substr(0, first), .job_id = text.substr(last + 5)};
                                  }
                              });
                !r)
            {
                return std::unexpected(r.error());
            }
            return out;
        }
        if (entity_kind != "plan" && entity_kind != "task" && entity_kind != "question")
        {
            return out;
        }
        if (auto r = each(db,
                          "SELECT reason, COALESCE(edited_at, '') FROM work_edit_history WHERE entity_kind = ?1 AND entity_id = ?2 AND field_name = 'moved' "
                          "ORDER BY edited_at DESC, {SEQ} DESC LIMIT 1",
                          {std::string(entity_kind), std::string(entity_id)},
                          [&out](const Statement& s) {
                              // "<from>-><to>|job <id>"
                              const std::string reason = opt_text(s, 0);
                              const auto last = reason.rfind("|job ");
                              auto names = split_arrow(std::string_view(reason).substr(0, last == std::string::npos ? reason.size() : last));
                              if (names)
                              {
                                  out = MovedMark{.from = names->first,
                                                  .to = names->second,
                                                  .at = s.column_text(1),
                                                  .job_id = last == std::string::npos ? std::string{} : reason.substr(last + 5)};
                              }
                          });
            !r)
        {
            return std::unexpected(r.error());
        }
        return out;
    }

    std::expected<bool, Error> write_moved_mark(Database& db, std::string_view entity_kind, const std::string& entity_id, const std::string& from,
                                                const std::string& to, const std::string& job_id)
    {
        if (entity_kind == "memory")
        {
            return mark_memory(db, entity_id, from, to, job_id);
        }
        if (entity_kind == "plan" || entity_kind == "task" || entity_kind == "question")
        {
            return mark_work(db, entity_kind, entity_id, from, to, job_id);
        }
        return std::unexpected(name_error("moved mark", "no mark for a row of kind \"" + std::string(entity_kind) + "\""));
    }

    std::string moved_mark_line(const MovedMark& mark)
    {
        const std::string date = mark.at.substr(0, std::min<std::size_t>(mark.at.size(), 10));
        return "moved from " + mark.from + " to " + mark.to + " on " + date + "; the text may still say " + mark.from;
    }

    std::expected<std::string, Error> moved_line_for(Database& db, std::string_view entity_kind, std::string_view entity_id)
    {
        auto mark = latest_moved_mark(db, entity_kind, entity_id);
        if (!mark)
        {
            return std::unexpected(mark.error());
        }
        return *mark ? moved_mark_line(**mark) : std::string{};
    }

    // ---- old names ----------------------------------------------------------------------------------------------------

    std::expected<std::vector<std::pair<std::string, std::string>>, Error> renamed_name_pairs(Database& db)
    {
        std::vector<std::pair<std::string, std::string>> out;
        if (auto r = each(db, "SELECT old_value, new_value FROM rename_map WHERE kind IN ('workspace_slug', 'repo_name') ORDER BY rename_id", {},
                          [&out](const Statement& s) { out.emplace_back(s.column_text(0), s.column_text(1)); });
            !r)
        {
            return std::unexpected(r.error());
        }
        return out;
    }

    std::vector<std::string> old_name_queries(const std::vector<std::pair<std::string, std::string>>& pairs, std::string_view normalized_query,
                                              std::size_t cap)
    {
        std::vector<std::string> out;
        if (pairs.empty() || normalized_query.empty())
        {
            return out;
        }
        // (old words, new words) of every renamed name, lower case.
        std::vector<std::pair<std::vector<std::string>, std::vector<std::string>>> spelled;
        for (const auto& [old_name, new_name] : pairs)
        {
            auto old_words = words_of(old_name);
            auto new_words = words_of(new_name);
            if (!old_words.empty() && !new_words.empty() && old_words != new_words)
            {
                spelled.emplace_back(std::move(old_words), std::move(new_words));
            }
        }
        const auto split = [](const std::string& text) {
            std::vector<std::string> words;
            std::size_t start = 0;
            while (start < text.size())
            {
                const auto end = text.find(' ', start);
                const auto stop = end == std::string::npos ? text.size() : end;
                if (stop > start)
                {
                    words.push_back(text.substr(start, stop - start));
                }
                start = stop + 1;
            }
            return words;
        };
        std::vector<std::string> frontier{lower(normalized_query)};
        std::unordered_set<std::string> seen{frontier.front()};
        // Breadth-first over the replacements, so a chain a -> b -> c reaches "a" from "c".
        while (!frontier.empty() && out.size() < cap)
        {
            std::vector<std::string> next;
            for (const auto& query : frontier)
            {
                const auto words = split(query);
                for (const auto& [old_words, new_words] : spelled)
                {
                    std::vector<std::string> replaced;
                    bool any = false;
                    for (std::size_t i = 0; i < words.size();)
                    {
                        const bool match = i + new_words.size() <= words.size() &&
                                           std::equal(new_words.begin(), new_words.end(), words.begin() + static_cast<std::ptrdiff_t>(i));
                        if (match)
                        {
                            replaced.insert(replaced.end(), old_words.begin(), old_words.end());
                            i += new_words.size();
                            any = true;
                        }
                        else
                        {
                            replaced.push_back(words[i]);
                            ++i;
                        }
                    }
                    if (!any)
                    {
                        continue;
                    }
                    const std::string text = join_words(replaced);
                    if (!text.empty() && seen.insert(text).second)
                    {
                        out.push_back(text);
                        next.push_back(text);
                        if (out.size() >= cap)
                        {
                            return out;
                        }
                    }
                }
            }
            frontier = std::move(next);
        }
        return out;
    }

    std::vector<std::string> old_name_words(const std::vector<std::pair<std::string, std::string>>& pairs, std::string_view word, std::size_t cap)
    {
        std::vector<std::string> out;
        for (const auto& query : old_name_queries(pairs, lower(word), cap))
        {
            if (query.find(' ') == std::string::npos)
            {
                out.push_back(query);
            }
        }
        return out;
    }
} // namespace kaarne::Storage
