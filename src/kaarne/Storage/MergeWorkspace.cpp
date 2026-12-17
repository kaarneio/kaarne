// SPDX-License-Identifier: AGPL-3.0-or-later
// See MergeWorkspace.hpp.
#include "kaarne/Storage/MergeWorkspace.hpp"

#include "kaarne/Storage/NameOps.hpp"
#include "kaarne/Storage/Statement.hpp"
#include "kaarne/Storage/WorkspaceStore.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <format>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace kaarne::Storage
{
    namespace
    {
        using Bind = std::variant<std::monostate, std::int64_t, std::string>;

        constexpr std::string_view kMerge = "merge_workspace";

        [[nodiscard]] Error merge_error(std::string message)
        {
            return Error{.code = 0, .message = std::string(kMerge) + ": " + std::move(message)};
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

        [[nodiscard]] std::string id_list_sql(std::size_t n, int first_param)
        {
            std::string out;
            for (std::size_t i = 0; i < n; ++i)
            {
                out += (i == 0 ? "?" : ", ?") + std::to_string(first_param + static_cast<int>(i));
            }
            return out.empty() ? std::string("NULL") : out;
        }

        [[nodiscard]] std::string join(const std::vector<std::string>& parts, std::string_view sep)
        {
            std::string out;
            for (const auto& p : parts)
            {
                out += (out.empty() ? "" : std::string(sep)) + p;
            }
            return out;
        }

        // ---- the rule tables ---------------------------------------------------------------------------------------

        constexpr std::array<MergeTableRule, 27> kRules{{
            {"workspace", "workspace_id", MergeRule::Self},
            {"memory", "workspace_id", MergeRule::Content},
            {"plan", "workspace_id", MergeRule::Content},
            {"task", "workspace_id", MergeRule::Content},
            {"question", "workspace_id", MergeRule::Content},
            {"question_proposal", "workspace_id", MergeRule::Content},
            {"goal", "workspace_id", MergeRule::Content},
            {"journal", "workspace_id", MergeRule::Content},
            {"agent_session", "workspace_id", MergeRule::Content},
            {"agent_notification", "workspace_id", MergeRule::Content},
            {"message_thread", "workspace_id", MergeRule::Content},
            {"agent_watch", "workspace_id", MergeRule::Content},
            {"memory_tombstone", "workspace_id", MergeRule::Content},
            {"role_policy_proposal", "workspace_id", MergeRule::Content},
            {"workspace_member", "workspace_id", MergeRule::Members},
            {"workspace_link", "from_workspace_id", MergeRule::Links},
            {"workspace_link", "to_workspace_id", MergeRule::Links},
            {"repo_link", "from_workspace_id", MergeRule::Links}, // One direction, so one side
            {"role_default", "workspace_id", MergeRule::KeepBoth},
            {"agent_profile", "workspace_id", MergeRule::KeepBoth},
            {"channel", "workspace_id", MergeRule::KeepBoth},
            {"brief", "workspace_id", MergeRule::KeepBoth},
            {"org_chart", "workspace_id", MergeRule::KeepBoth},
            {"role_policy", "workspace_id", MergeRule::KeepBoth},
            {"execution_variant", "workspace_id", MergeRule::KeepBoth},
            {"legacy_role_alias", "workspace_id", MergeRule::KeepBoth},
            {"repo", "workspace_id", MergeRule::Repo},
        }};
        // rename_map is listed by merge_workspace_rules() too (kMapRule), but counted on its own: its rows are
        // re-pointed in remove_workspace, after the count of everything else.
        constexpr MergeTableRule kMapRule{"rename_map", "workspace_id", MergeRule::Map};

        // A content table: its primary key and the kind of moved mark its rows get ("" = none).
        struct ContentTable
        {
            std::string_view table;
            std::string_view pk;
            std::string_view mark;
        };
        constexpr std::array<ContentTable, 13> kContent{{
            {"memory", "memory_id", "memory"},
            {"plan", "plan_id", "plan"},
            {"task", "task_id", "task"},
            {"question", "question_id", "question"},
            {"question_proposal", "proposal_id", ""},
            {"goal", "goal_id", ""},
            {"journal", "journal_id", ""},
            {"agent_session", "session_id", ""},
            {"agent_notification", "notification_id", ""},
            {"message_thread", "thread_id", ""},
            {"agent_watch", "watch_id", ""},
            {"memory_tombstone", "memory_id", ""},
            {"role_policy_proposal", "proposal_id", ""},
        }};

        // A table whose name is unique per workspace (keep both).
        struct KeyedTable
        {
            std::string_view table;
            std::string_view key;     // the name column
            std::string_view partial; // the unique index's WHERE ("" = none)
            std::size_t max_len;      // the name's CHECK length (0 = none)
            std::array<std::string_view, 5> show;
            std::string_view what; // in a sentence
        };
        constexpr std::array<KeyedTable, 8> kKeyed{{
            {"role_default", "role", "", 0, {"role", "endpoint_id", "model", "effort", "updated_at"}, "role default"},
            {"agent_profile", "name", "", 0, {"profile_id", "name", "role", "model", "updated_at"}, "agent profile"},
            {"channel", "name", "", 0, {"channel_id", "name", "topic", "created_at", "archived_at"}, "channel"},
            {"brief", "name", "", 200, {"id", "name", "created_at", "", ""}, "brief"},
            {"org_chart", "name", "", 200, {"chart_id", "name", "kind", "workspace_default", "created_at"}, "org chart"},
            {"role_policy", "policy_key", "", 0, {"policy_id", "policy_key", "display_name", "current_revision", "updated_at"}, "role policy"},
            {"execution_variant", "label", "retired_at IS NULL", 0, {"variant_id", "label", "policy_id", "variant_key", "is_default"},
             "execution variant"},
            {"legacy_role_alias", "label", "", 0, {"label", "policy_id", "variant_id", "created_at", ""}, "legacy role alias"},
        }};

        [[nodiscard]] std::string partial_and(const KeyedTable& t)
        {
            return t.partial.empty() ? std::string{} : " AND " + std::string(t.partial);
        }

        [[nodiscard]] int role_rank(std::string_view role)
        {
            return role == "maintainer" ? 3 : role == "contributor" ? 2 : 1;
        }

        // ---- what a merge does, computed from the current rows (the dry run and every writing phase use it) ----

        struct Ids
        {
            std::int64_t a = 0;
            std::int64_t b = 0;
            std::string a_slug;
            std::string b_slug;
        };

        struct Rename
        {
            std::size_t rule = 0; // index into kKeyed
            std::string old_name;
            std::string new_name;
            nlohmann::json incoming; // A's row
            nlohmann::json existing; // B's row
        };

        struct RepoMove
        {
            std::int64_t repo_id = 0;
            std::string root_path;
            std::string old_key;
            std::string new_key;
            std::string existing_root; // B's repo of that key, when it collides
        };

        struct MemberMerge
        {
            std::int64_t principal_id = 0;
            std::string principal;
            std::string a_role;
            std::string b_role; // "" = not a member of B
        };

        struct LinkMerge
        {
            std::int64_t from = 0;
            std::int64_t to = 0;
            std::int64_t new_from = 0;
            std::int64_t new_to = 0;
            std::string outcome; // moved | self_link_dropped | duplicate_dropped
        };

        // One repo_link row the merge touches. A row of A moves to B; a row of
        // A whose (B, repo) pair B already has is a duplicate; a row of A or of B whose repo is (or becomes, by the
        // repos phase) one of B's own repos is pointless and dropped.
        struct RepoLinkMerge
        {
            std::int64_t from = 0; // A, or B for one of B's rows that becomes pointless
            std::int64_t repo_id = 0;
            std::string outcome; // moved | duplicate_dropped | own_repo_dropped
        };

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

        [[nodiscard]] std::expected<std::string, Error> slug_of(Database& db, std::int64_t workspace_id)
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

        // One row of a keyed table as JSON (its show columns).
        [[nodiscard]] std::expected<nlohmann::json, Error> show_row(Database& db, const KeyedTable& t, std::int64_t workspace_id, const std::string& name)
        {
            std::vector<std::string> cols;
            for (const auto c : t.show)
            {
                if (!c.empty())
                {
                    cols.emplace_back(c);
                }
            }
            nlohmann::json out = nlohmann::json::object();
            out["workspaceId"] = workspace_id;
            const std::string sql = "SELECT " + join(cols, ", ") + " FROM " + std::string(t.table) + " WHERE workspace_id = ?1 AND " +
                                    std::string(t.key) + " = ?2" + partial_and(t);
            if (auto r = each(db, sql, {workspace_id, name},
                              [&](const Statement& s) {
                                  for (std::size_t i = 0; i < cols.size(); ++i)
                                  {
                                      const int c = static_cast<int>(i);
                                      out[cols[i]] = s.column_is_null(c) ? nlohmann::json(nullptr) : nlohmann::json(s.column_text(c));
                                  }
                              });
                !r)
            {
                return std::unexpected(r.error());
            }
            return out;
        }

        // "<base>-from-<a>", then "-2", "-3" ...: free in A and B and not chosen in this pass.
        [[nodiscard]] std::expected<std::string, Error> free_name(Database& db, const KeyedTable& t, const Ids& ids, const std::string& base,
                                                                  const std::set<std::string>& taken)
        {
            for (int n = 1; n < 1000; ++n)
            {
                const std::string suffix = "-from-" + ids.a_slug + (n == 1 ? std::string{} : "-" + std::to_string(n));
                std::string stem = base;
                if (t.max_len != 0 && stem.size() + suffix.size() > t.max_len)
                {
                    stem = stem.substr(0, t.max_len > suffix.size() ? t.max_len - suffix.size() : 0);
                }
                const std::string candidate = stem + suffix;
                if (taken.contains(candidate))
                {
                    continue;
                }
                auto used = count(db,
                                  "SELECT COUNT(*) FROM " + std::string(t.table) + " WHERE workspace_id IN (?1, ?2) AND " + std::string(t.key) +
                                      " = ?3" + partial_and(t),
                                  {ids.a, ids.b, candidate});
                if (!used)
                {
                    return std::unexpected(used.error());
                }
                if (*used == 0)
                {
                    return candidate;
                }
            }
            return std::unexpected(merge_error("no free name for " + std::string(t.what) + " \"" + base + "\""));
        }

        [[nodiscard]] std::expected<std::vector<Rename>, Error> plan_renames(Database& db, const Ids& ids)
        {
            std::vector<Rename> out;
            for (std::size_t i = 0; i < kKeyed.size(); ++i)
            {
                const KeyedTable& t = kKeyed[i];
                std::vector<std::string> names;
                const std::string key(t.key);
                if (auto r = each(db,
                                  "SELECT a." + key + " FROM " + std::string(t.table) + " a WHERE a.workspace_id = ?1" +
                                      (t.partial.empty() ? std::string{} : " AND a." + std::string(t.partial)) + " AND EXISTS (SELECT 1 FROM " +
                                      std::string(t.table) + " b WHERE b.workspace_id = ?2 AND b." + key + " = a." + key +
                                      (t.partial.empty() ? std::string{} : " AND b." + std::string(t.partial)) + ") ORDER BY a." + key,
                                  {ids.a, ids.b}, [&names](const Statement& s) { names.push_back(s.column_text(0)); });
                    !r)
                {
                    return std::unexpected(r.error());
                }
                std::set<std::string> taken;
                for (const auto& name : names)
                {
                    auto fresh = free_name(db, t, ids, name, taken);
                    auto incoming = show_row(db, t, ids.a, name);
                    auto existing = show_row(db, t, ids.b, name);
                    if (!fresh || !incoming || !existing)
                    {
                        return std::unexpected(!fresh ? fresh.error() : !incoming ? incoming.error() : existing.error());
                    }
                    taken.insert(*fresh);
                    out.push_back(Rename{.rule = i, .old_name = name, .new_name = *fresh, .incoming = std::move(*incoming), .existing = std::move(*existing)});
                }
            }
            return out;
        }

        // The default org chart of a workspace (its name), or "".
        [[nodiscard]] std::expected<std::string, Error> default_chart(Database& db, std::int64_t workspace_id)
        {
            std::string out;
            if (auto r = each(db, "SELECT name FROM org_chart WHERE workspace_id = ?1 AND workspace_default = 1", {workspace_id},
                              [&out](const Statement& s) { out = s.column_text(0); });
                !r)
            {
                return std::unexpected(r.error());
            }
            return out;
        }

        // The key every repo of a workspace is named by (repo_key, or derived while it is NULL): key -> root_path.
        [[nodiscard]] std::expected<std::map<std::string, std::string>, Error> effective_keys(Database& db, std::int64_t workspace_id)
        {
            std::map<std::string, std::string> out;
            if (auto r = each(db, "SELECT root_path, repo_key FROM repo WHERE workspace_id = ?1 ORDER BY repo_id", {workspace_id},
                              [&out](const Statement& s) {
                                  const std::string root = s.column_text(0);
                                  out.emplace(s.column_is_null(1) ? derived_repo_key(root) : s.column_text(1), root);
                              });
                !r)
            {
                return std::unexpected(r.error());
            }
            return out;
        }

        [[nodiscard]] std::expected<std::vector<RepoMove>, Error> plan_repos(Database& db, const Ids& ids)
        {
            auto b_keys = effective_keys(db, ids.b);
            if (!b_keys)
            {
                return std::unexpected(b_keys.error());
            }
            std::vector<RepoMove> out;
            if (auto r = each(db, "SELECT repo_id, root_path, repo_key FROM repo WHERE workspace_id = ?1 ORDER BY repo_id", {ids.a},
                              [&out](const Statement& s) {
                                  const std::string root = s.column_text(1);
                                  out.push_back(RepoMove{.repo_id = s.column_int64(0),
                                                         .root_path = root,
                                                         .old_key = s.column_is_null(2) ? derived_repo_key(root) : s.column_text(2)});
                              });
                !r)
            {
                return std::unexpected(r.error());
            }
            std::set<std::string> taken;
            for (const auto& [key, root] : *b_keys)
            {
                taken.insert(key);
            }
            for (const auto& move : out)
            {
                taken.insert(move.old_key); // A's own keys stay taken for each other's fresh names
            }
            std::set<std::string> chosen;
            for (auto& move : out)
            {
                const auto hit = b_keys->find(move.old_key);
                if (hit == b_keys->end())
                {
                    move.new_key = move.old_key;
                    continue;
                }
                move.existing_root = hit->second;
                for (int n = 1;; ++n)
                {
                    const std::string candidate = move.old_key + "-from-" + ids.a_slug + (n == 1 ? std::string{} : "-" + std::to_string(n));
                    if (!taken.contains(candidate) && !chosen.contains(candidate))
                    {
                        move.new_key = candidate;
                        chosen.insert(candidate);
                        break;
                    }
                }
            }
            return out;
        }

        [[nodiscard]] std::expected<std::vector<MemberMerge>, Error> plan_members(Database& db, const Ids& ids)
        {
            std::vector<MemberMerge> out;
            if (auto r = each(db,
                              "SELECT m.principal_id, COALESCE(p.slug, ''), m.role, COALESCE(b.role, '') FROM workspace_member m "
                              "LEFT JOIN principal p ON p.principal_id = m.principal_id "
                              "LEFT JOIN workspace_member b ON b.workspace_id = ?2 AND b.principal_id = m.principal_id "
                              "WHERE m.workspace_id = ?1 ORDER BY m.principal_id",
                              {ids.a, ids.b},
                              [&out](const Statement& s) {
                                  out.push_back(MemberMerge{.principal_id = s.column_int64(0),
                                                            .principal = s.column_text(1),
                                                            .a_role = s.column_text(2),
                                                            .b_role = s.column_text(3)});
                              });
                !r)
            {
                return std::unexpected(r.error());
            }
            return out;
        }

        [[nodiscard]] std::expected<std::vector<LinkMerge>, Error> plan_links(Database& db, const Ids& ids)
        {
            std::vector<LinkMerge> out;
            if (auto r = each(db,
                              "SELECT from_workspace_id, to_workspace_id FROM workspace_link WHERE from_workspace_id = ?1 OR to_workspace_id = ?1 "
                              "ORDER BY from_workspace_id, to_workspace_id",
                              {ids.a}, [&out](const Statement& s) { out.push_back(LinkMerge{.from = s.column_int64(0), .to = s.column_int64(1)}); });
                !r)
            {
                return std::unexpected(r.error());
            }
            std::set<std::pair<std::int64_t, std::int64_t>> result;
            if (auto r = each(db, "SELECT from_workspace_id, to_workspace_id FROM workspace_link WHERE from_workspace_id = ?1 OR to_workspace_id = ?1", {ids.b},
                              [&result](const Statement& s) { result.insert({s.column_int64(0), s.column_int64(1)}); });
                !r)
            {
                return std::unexpected(r.error());
            }
            for (auto& link : out)
            {
                link.new_from = link.from == ids.a ? ids.b : link.from;
                link.new_to = link.to == ids.a ? ids.b : link.to;
                if (link.new_from == link.new_to)
                {
                    link.outcome = "self_link_dropped";
                }
                else if (!result.insert({link.new_from, link.new_to}).second)
                {
                    link.outcome = "duplicate_dropped";
                }
                else
                {
                    link.outcome = "moved";
                }
            }
            return out;
        }

        [[nodiscard]] std::expected<std::vector<RepoLinkMerge>, Error> plan_repo_links(Database& db, const Ids& ids)
        {
            std::set<std::int64_t> own_after; // B's repos once the repos phase has moved A's
            std::set<std::int64_t> a_repos;
            if (auto r = each(db, "SELECT repo_id, workspace_id FROM repo WHERE workspace_id = ?1 OR workspace_id = ?2", {ids.a, ids.b},
                              [&](const Statement& s) {
                                  own_after.insert(s.column_int64(0));
                                  if (s.column_int64(1) == ids.a)
                                  {
                                      a_repos.insert(s.column_int64(0));
                                  }
                              });
                !r)
            {
                return std::unexpected(r.error());
            }
            std::set<std::int64_t> b_targets;
            if (auto r = each(db, "SELECT to_repo_id FROM repo_link WHERE from_workspace_id = ?1", {ids.b},
                              [&b_targets](const Statement& s) { b_targets.insert(s.column_int64(0)); });
                !r)
            {
                return std::unexpected(r.error());
            }
            std::vector<RepoLinkMerge> out;
            if (auto r = each(db, "SELECT to_repo_id FROM repo_link WHERE from_workspace_id = ?1 ORDER BY to_repo_id", {ids.a},
                              [&](const Statement& s) { out.push_back(RepoLinkMerge{.from = ids.a, .repo_id = s.column_int64(0)}); });
                !r)
            {
                return std::unexpected(r.error());
            }
            std::set<std::int64_t> result = b_targets;
            for (auto& link : out)
            {
                link.outcome = own_after.contains(link.repo_id)           ? "own_repo_dropped"
                               : !result.insert(link.repo_id).second ? "duplicate_dropped"
                                                                     : "moved";
            }
            for (const auto repo_id : b_targets)
            {
                if (a_repos.contains(repo_id))
                {
                    out.push_back(RepoLinkMerge{.from = ids.b, .repo_id = repo_id, .outcome = "own_repo_dropped"});
                }
            }
            return out;
        }

        // Rows of `workspace_id` per (table.column) of every rule but Self and Map.
        [[nodiscard]] std::expected<std::map<std::string, std::int64_t>, Error> rows_per_table(Database& db, std::int64_t workspace_id)
        {
            std::map<std::string, std::int64_t> out;
            for (const auto& rule : kRules)
            {
                if (rule.rule == MergeRule::Self)
                {
                    continue;
                }
                auto n = count(db, "SELECT COUNT(*) FROM " + std::string(rule.table) + " WHERE " + std::string(rule.column) + " = ?1", {workspace_id});
                if (!n)
                {
                    return std::unexpected(n.error());
                }
                out[std::string(rule.table) + (rule.rule == MergeRule::Links ? "." + std::string(rule.column) : std::string{})] = *n;
            }
            auto n = count(db, "SELECT COUNT(*) FROM rename_map WHERE workspace_id = ?1", {workspace_id});
            if (!n)
            {
                return std::unexpected(n.error());
            }
            out["rename_map"] = *n;
            return out;
        }

        // Every row that still names `workspace_id` (rename_map excluded): "table: n" parts, empty when none.
        [[nodiscard]] std::expected<std::vector<std::string>, Error> rows_left(Database& db, std::int64_t workspace_id, bool with_map)
        {
            auto counts = rows_per_table(db, workspace_id);
            if (!counts)
            {
                return std::unexpected(counts.error());
            }
            std::vector<std::string> out;
            for (const auto& [table, n] : *counts)
            {
                if (n != 0 && (with_map || table != "rename_map"))
                {
                    out.push_back(table + ": " + std::to_string(n));
                }
            }
            return out;
        }

        // The cleanup the user has to do by hand after the renames ("clean up needed").
        [[nodiscard]] std::expected<std::vector<std::string>, Error> cleanup_lines(Database& db, const Ids& ids, const std::vector<Rename>& renames,
                                                                                   const std::vector<RepoMove>& repos, const std::string& cleared_chart)
        {
            std::vector<std::string> out;
            for (const auto& r : renames)
            {
                const KeyedTable& t = kKeyed[r.rule];
                std::string line = std::string(t.what) + " \"" + r.old_name + "\" of " + ids.a_slug + " is now \"" + r.new_name + "\" in " + ids.b_slug +
                                   ": the name \"" + r.old_name + "\" means " + ids.b_slug + "'s row";
                if (t.table == "role_default")
                {
                    line += "; the renamed role default is used by nothing -- copy what you need into " + ids.b_slug + "'s and delete it";
                }
                else if (t.table == "agent_profile")
                {
                    line += " (launch role=\"" + r.old_name + "\"); keep, rename or delete \"" + r.new_name + "\"";
                }
                else if (t.table == "legacy_role_alias")
                {
                    line += "; old sessions of " + ids.a_slug + " whose role label is \"" + r.old_name + "\" now resolve through " + ids.b_slug + "'s alias";
                }
                else
                {
                    line += "; keep, rename or delete \"" + r.new_name + "\"";
                }
                out.push_back(std::move(line));
                if (t.table != "brief")
                {
                    continue;
                }
                // A brief is named by text ("<name>@v<N>"): A's rows that name it now read B's brief.
                // Matched here, not in SQL: "<name>" or "<name>@v<N>" (BriefStore's ref), the same on every backend.
                const auto names_it = [&r](const std::string& ref) { return ref == r.old_name || ref.starts_with(r.old_name + "@"); };
                if (auto q = each(db, "SELECT name, default_brief_ref FROM agent_profile WHERE workspace_id = ?1 AND default_brief_ref IS NOT NULL ORDER BY name",
                                  {ids.a},
                                  [&](const Statement& s) {
                                      if (!names_it(s.column_text(1)))
                                      {
                                          return;
                                      }
                                      out.push_back("agent profile \"" + s.column_text(0) + "\" of " + ids.a_slug + " names the brief \"" +
                                                    s.column_text(1) + "\" by text: after the merge that is " + ids.b_slug + "'s brief; " +
                                                    ids.a_slug + "'s is \"" + r.new_name + "\" -- edit the ref");
                                  });
                    !q)
                {
                    return std::unexpected(q.error());
                }
                if (auto q = each(db,
                                  "SELECT p.policy_key, v.default_brief_ref FROM role_policy p JOIN role_policy_revision v ON v.policy_id = p.policy_id "
                                  "AND v.revision = p.current_revision WHERE p.workspace_id = ?1 AND v.default_brief_ref IS NOT NULL ORDER BY p.policy_key",
                                  {ids.a},
                                  [&](const Statement& s) {
                                      if (!names_it(s.column_text(1)))
                                      {
                                          return;
                                      }
                                      out.push_back("role policy \"" + s.column_text(0) + "\" of " + ids.a_slug + " names the brief \"" +
                                                    s.column_text(1) + "\" by text: after the merge that is " + ids.b_slug + "'s brief; " +
                                                    ids.a_slug + "'s is \"" + r.new_name + "\" -- write a new revision with the ref");
                                  });
                    !q)
                {
                    return std::unexpected(q.error());
                }
            }
            if (!cleared_chart.empty())
            {
                out.push_back("both workspaces had a default org chart: " + ids.b_slug + "'s stays the default, " + ids.a_slug + "'s \"" + cleared_chart +
                              "\" is kept without the flag; plans, tasks and sessions that named it keep it");
            }
            for (const auto& repo : repos)
            {
                if (repo.new_key != repo.old_key)
                {
                    out.push_back("repo \"" + ids.a_slug + "/" + repo.old_key + "\" is now \"" + ids.b_slug + "/" + repo.new_key + "\" (" + ids.b_slug +
                                  " already has \"" + repo.old_key + "\"); the old name still leads to it; rename the key if you want");
                }
            }
            return out;
        }

        struct MergePlan
        {
            Ids ids;
            std::map<std::string, std::int64_t> rows_a;
            std::map<std::string, std::int64_t> rows_b;
            std::vector<Rename> renames;
            std::vector<RepoMove> repos;
            std::vector<MemberMerge> members;
            std::vector<LinkMerge> links;
            std::vector<RepoLinkMerge> repo_links;
            std::string cleared_chart; // A's default chart that loses the flag (its name after the merge), or ""
            nlohmann::json same_names = nlohmann::json::array();
            std::vector<std::string> cleanup;
            nlohmann::json running = nlohmann::json::array();
            std::vector<std::string> not_ready;
        };

        [[nodiscard]] std::expected<Ids, Error> live_ids(Database& db, const MergeWorkspaceParams& params)
        {
            auto a = live_workspace_id(db, params.from);
            auto b = live_workspace_id(db, params.to);
            if (!a || !b)
            {
                return std::unexpected(!a ? a.error() : b.error());
            }
            if (!*a || !*b)
            {
                return std::unexpected(merge_error("no workspace has the slug \"" + (!*a ? params.from : params.to) + "\""));
            }
            return Ids{.a = **a, .b = **b, .a_slug = params.from, .b_slug = params.to};
        }

        [[nodiscard]] std::expected<MergePlan, Error> plan_merge(Database& db, const MergeWorkspaceParams& params)
        {
            auto ids = live_ids(db, params);
            if (!ids)
            {
                return std::unexpected(ids.error());
            }
            MergePlan plan{.ids = *ids};
            auto rows_a = rows_per_table(db, ids->a);
            auto rows_b = rows_per_table(db, ids->b);
            auto renames = plan_renames(db, *ids);
            auto repos = plan_repos(db, *ids);
            auto members = plan_members(db, *ids);
            auto links = plan_links(db, *ids);
            auto repo_links = plan_repo_links(db, *ids);
            auto chart_a = default_chart(db, ids->a);
            auto chart_b = default_chart(db, ids->b);
            if (!rows_a || !rows_b || !renames || !repos || !members || !links || !repo_links || !chart_a || !chart_b)
            {
                return std::unexpected(!rows_a    ? rows_a.error()
                                       : !rows_b  ? rows_b.error()
                                       : !renames ? renames.error()
                                       : !repos   ? repos.error()
                                       : !members ? members.error()
                                       : !links   ? links.error()
                                       : !repo_links ? repo_links.error()
                                       : !chart_a ? chart_a.error()
                                                  : chart_b.error());
            }
            plan.rows_a = std::move(*rows_a);
            plan.rows_b = std::move(*rows_b);
            plan.renames = std::move(*renames);
            plan.repos = std::move(*repos);
            plan.members = std::move(*members);
            plan.links = std::move(*links);
            plan.repo_links = std::move(*repo_links);
            if (!chart_a->empty() && !chart_b->empty())
            {
                plan.cleared_chart = *chart_a;
                for (const auto& r : plan.renames)
                {
                    if (kKeyed[r.rule].table == "org_chart" && r.old_name == *chart_a)
                    {
                        plan.cleared_chart = r.new_name;
                    }
                }
            }
            // Same names that are not a key: both rows are kept as they are ("same targets found").
            if (auto r = each(db,
                              "SELECT a.journal_id, a.title, b.journal_id FROM journal a JOIN journal b ON b.title = a.title AND b.workspace_id = ?2 "
                              "WHERE a.workspace_id = ?1 ORDER BY a.title, a.journal_id",
                              {ids->a, ids->b},
                              [&plan](const Statement& s) {
                                  plan.same_names.push_back(nlohmann::json{{"row", "journal"}, {"name", s.column_text(1)}, {"fromId", s.column_text(0)},
                                                                           {"toId", s.column_text(2)},
                                                                           {"why", "a journal title is not a key: both are kept; a write by title is ambiguous "
                                                                                   "until you rename one"}});
                              });
                !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = each(db,
                              "SELECT a.goal_id, a.title, b.goal_id FROM goal a JOIN goal b ON (b.title = a.title OR (a.tag IS NOT NULL AND b.tag = a.tag)) "
                              "AND b.workspace_id = ?2 WHERE a.workspace_id = ?1 ORDER BY a.title, a.goal_id",
                              {ids->a, ids->b},
                              [&plan](const Statement& s) {
                                  plan.same_names.push_back(nlohmann::json{{"row", "goal"}, {"name", s.column_text(1)}, {"fromId", s.column_text(0)},
                                                                           {"toId", s.column_text(2)},
                                                                           {"why", "same title or release tag: both goals are kept; merge them by hand"}});
                              });
                !r)
            {
                return std::unexpected(r.error());
            }
            auto current_a = count(db, "SELECT COUNT(*) FROM goal WHERE workspace_id = ?1 AND status = 'current'", {ids->a});
            auto current_b = count(db, "SELECT COUNT(*) FROM goal WHERE workspace_id = ?1 AND status = 'current'", {ids->b});
            if (!current_a || !current_b)
            {
                return std::unexpected(!current_a ? current_a.error() : current_b.error());
            }
            if (*current_a > 0 && *current_b > 0)
            {
                plan.same_names.push_back(nlohmann::json{{"row", "goal"}, {"name", "status current"},
                                                         {"why", "both workspaces have a current goal; after the merge " + ids->b_slug + " has " +
                                                                     std::to_string(*current_a + *current_b) + " -- freeze or drop the extra ones"}});
            }
            auto cleanup = cleanup_lines(db, *ids, plan.renames, plan.repos, plan.cleared_chart);
            if (!cleanup)
            {
                return std::unexpected(cleanup.error());
            }
            plan.cleanup = std::move(*cleanup);
            std::vector<std::string> running_ids;
            if (auto r = each(db, "SELECT session_id, COALESCE(title, '') FROM agent_session WHERE workspace_id = ?1 AND status = 'running' ORDER BY session_id",
                              {ids->a},
                              [&](const Statement& s) {
                                  running_ids.push_back(s.column_text(0));
                                  plan.running.push_back(nlohmann::json{{"sessionId", s.column_text(0)}, {"title", s.column_text(1)}});
                              });
                !r)
            {
                return std::unexpected(r.error());
            }
            if (!running_ids.empty())
            {
                plan.not_ready.push_back("every session of \"" + ids->a_slug + "\" must be stopped before the merge: " + std::to_string(running_ids.size()) +
                                         " running (" + join(running_ids, ", ") + ")");
            }
            return plan;
        }

        [[nodiscard]] std::int64_t merge_count(const MergePlan& plan)
        {
            std::int64_t total = 1; // the A row itself
            for (const auto& [table, n] : plan.rows_a)
            {
                total += n;
            }
            for (const auto& link : plan.repo_links)
            {
                total += link.from == plan.ids.b ? 1 : 0; // a row of B dropped as pointless (A's rows are in rows_a)
            }
            return total;
        }

        // Rows of B per table once the merge is done, as the plan sees it now.
        [[nodiscard]] std::map<std::string, std::int64_t> expected_after(const MergePlan& plan)
        {
            std::map<std::string, std::int64_t> out;
            for (const auto& [table, n] : plan.rows_b)
            {
                out[table] = n + plan.rows_a.at(table);
            }
            std::int64_t new_members = 0;
            for (const auto& m : plan.members)
            {
                new_members += m.b_role.empty() ? 1 : 0;
            }
            out["workspace_member"] = plan.rows_b.at("workspace_member") + new_members;
            // Links: B's own (minus the ones that pointed at A, re-counted below), plus each moved one.
            std::set<std::pair<std::int64_t, std::int64_t>> links_after;
            std::int64_t from_b = 0;
            std::int64_t to_b = 0;
            for (const auto& link : plan.links)
            {
                if (link.outcome == "moved")
                {
                    from_b += link.new_from == plan.ids.b ? 1 : 0;
                    to_b += link.new_to == plan.ids.b ? 1 : 0;
                }
            }
            // A link between A and B leaves B's count when it is dropped.
            std::int64_t b_to_a = 0;
            std::int64_t a_to_b = 0;
            for (const auto& link : plan.links)
            {
                b_to_a += link.from == plan.ids.b ? 1 : 0;
                a_to_b += link.to == plan.ids.b ? 1 : 0;
            }
            out["workspace_link.from_workspace_id"] = plan.rows_b.at("workspace_link.from_workspace_id") - b_to_a + from_b;
            out["workspace_link.to_workspace_id"] = plan.rows_b.at("workspace_link.to_workspace_id") - a_to_b + to_b;
            // Repo links: B's own, minus the ones that become pointless, plus each moved one of A.
            std::int64_t repo_links_after = plan.rows_b.at("repo_link.from_workspace_id");
            for (const auto& link : plan.repo_links)
            {
                repo_links_after += link.outcome == "moved" ? 1 : link.from == plan.ids.b ? -1 : 0;
            }
            out["repo_link.from_workspace_id"] = repo_links_after;
            out["rename_map"] = plan.rows_b.at("rename_map") + plan.rows_a.at("rename_map"); // + the rows the job writes (result.countCheck)
            return out;
        }

        [[nodiscard]] nlohmann::json counts_json(const MergePlan& plan)
        {
            nlohmann::json out = nlohmann::json::object();
            const auto after = expected_after(plan);
            for (const auto& [table, n] : plan.rows_a)
            {
                out[table] = nlohmann::json{{"from", n}, {"to", plan.rows_b.at(table)}, {"toAfter", after.at(table)}};
            }
            return out;
        }

        [[nodiscard]] JobDryRun merge_report(const MergeWorkspaceParams& params, const MergePlan& plan)
        {
            const Ids& ids = plan.ids;
            nlohmann::json moved = nlohmann::json::array();
            for (const auto& [table, n] : plan.rows_a)
            {
                if (n == 0 || table.starts_with("workspace_link") || table.starts_with("repo_link") || table == "workspace_member" || table == "repo")
                {
                    continue;
                }
                moved.push_back(nlohmann::json{{"row", table}, {"title", std::to_string(n) + " row(s)"}, {"from", ids.a_slug}, {"to", ids.b_slug},
                                               {"why", table == "rename_map" ? "re-pointed to " + ids.b_slug + " so old names keep answering"
                                                                             : "moved as it is (memories, plans, tasks, questions get the moved mark)"}});
            }
            for (const auto& repo : plan.repos)
            {
                moved.push_back(nlohmann::json{{"row", "repo"}, {"id", std::to_string(repo.repo_id)}, {"title", repo.root_path},
                                               {"from", ids.a_slug + "/" + repo.old_key}, {"to", ids.b_slug + "/" + repo.new_key},
                                               {"why", repo.new_key == repo.old_key ? "moved; the old name resolves (rename_map)"
                                                                                    : "moved under a new key (" + ids.b_slug + " has \"" + repo.old_key +
                                                                                          "\"); the old name resolves to this repo"}});
            }
            nlohmann::json collisions = nlohmann::json::array();
            for (const auto& r : plan.renames)
            {
                const KeyedTable& t = kKeyed[r.rule];
                collisions.push_back(nlohmann::json{
                    {"table", t.table},
                    {"name", r.old_name},
                    {"why", std::string(t.what) + " \"" + r.old_name + "\" exists in both " + ids.a_slug + " and " + ids.b_slug},
                    {"reason", "keep both: " + ids.a_slug + "'s becomes \"" + r.new_name + "\""},
                    {"incoming", r.incoming},
                    {"existing", r.existing},
                    {"resolution", nlohmann::json{{"rule", "keep_both"}, {"renameTo", r.new_name}}},
                });
            }
            for (const auto& m : plan.members)
            {
                if (m.b_role.empty())
                {
                    continue;
                }
                const std::string keeps = role_rank(m.a_role) > role_rank(m.b_role) ? m.a_role : m.b_role;
                collisions.push_back(nlohmann::json{
                    {"table", "workspace_member"},
                    {"name", m.principal},
                    {"why", "member of both: " + ids.a_slug + " " + m.a_role + ", " + ids.b_slug + " " + m.b_role},
                    {"reason", "united: the higher role wins, " + keeps},
                    {"incoming", nlohmann::json{{"workspaceId", ids.a}, {"principalId", m.principal_id}, {"role", m.a_role}}},
                    {"existing", nlohmann::json{{"workspaceId", ids.b}, {"principalId", m.principal_id}, {"role", m.b_role}}},
                    {"resolution", nlohmann::json{{"rule", "higher_role"}, {"role", keeps}}},
                });
            }
            for (const auto& repo : plan.repos)
            {
                if (repo.existing_root.empty())
                {
                    continue;
                }
                collisions.push_back(nlohmann::json{
                    {"table", "repo"},
                    {"name", repo.old_key},
                    {"rootPath", repo.root_path},
                    {"why", "repo key \"" + repo.old_key + "\" exists in both (" + ids.b_slug + "'s is " + repo.existing_root + ")"},
                    {"reason", "keep both: " + ids.a_slug + "'s becomes \"" + ids.b_slug + "/" + repo.new_key + "\""},
                    {"incoming", nlohmann::json{{"workspaceId", ids.a}, {"repoId", repo.repo_id}, {"rootPath", repo.root_path}, {"key", repo.old_key}}},
                    {"existing", nlohmann::json{{"workspaceId", ids.b}, {"rootPath", repo.existing_root}, {"key", repo.old_key}}},
                    {"resolution", nlohmann::json{{"rule", "keep_both"}, {"renameTo", repo.new_key}}},
                });
            }
            nlohmann::json links = nlohmann::json::array();
            for (const auto& link : plan.links)
            {
                links.push_back(nlohmann::json{{"from", link.from}, {"to", link.to}, {"newFrom", link.new_from}, {"newTo", link.new_to}, {"outcome", link.outcome}});
                if (link.outcome != "moved")
                {
                    collisions.push_back(nlohmann::json{
                        {"table", "workspace_link"},
                        {"name", std::to_string(link.from) + "->" + std::to_string(link.to)},
                        {"why", link.outcome == "self_link_dropped" ? "a link between " + ids.a_slug + " and " + ids.b_slug + " would link " + ids.b_slug +
                                                                          " to itself"
                                                                    : ids.b_slug + " already has the same link"},
                        {"reason", "dropped (links are united)"},
                        {"resolution", nlohmann::json{{"rule", link.outcome}}},
                    });
                }
            }
            nlohmann::json repo_links = nlohmann::json::array();
            for (const auto& link : plan.repo_links)
            {
                repo_links.push_back(nlohmann::json{{"fromWorkspaceId", link.from}, {"repoId", link.repo_id}, {"newFrom", ids.b}, {"outcome", link.outcome}});
                if (link.outcome != "moved")
                {
                    collisions.push_back(nlohmann::json{
                        {"table", "repo_link"},
                        {"name", std::to_string(link.from) + "->repo " + std::to_string(link.repo_id)},
                        {"why", link.outcome == "own_repo_dropped"
                                    ? "repo " + std::to_string(link.repo_id) + " is one of " + ids.b_slug + "'s own repos after the merge"
                                    : ids.b_slug + " already links repo " + std::to_string(link.repo_id)},
                        {"reason", "dropped (a link to an own repo, or a second one to the same repo, adds nothing)"},
                        {"resolution", nlohmann::json{{"rule", link.outcome}}},
                    });
                }
            }
            if (!plan.cleared_chart.empty())
            {
                collisions.push_back(nlohmann::json{{"table", "org_chart"},
                                                    {"name", "workspace default"},
                                                    {"why", "both workspaces have a default org chart (one default per workspace)"},
                                                    {"reason", ids.b_slug + "'s stays the default; \"" + plan.cleared_chart + "\" loses the flag"},
                                                    {"resolution", nlohmann::json{{"rule", "target_default_wins"}, {"chart", plan.cleared_chart}}}});
            }
            nlohmann::json kept = nlohmann::json::array({
                nlohmann::json{{"row", "rows of " + ids.b_slug}, {"where", ids.b_slug}, {"why", "nothing of " + ids.b_slug + " is renamed or deleted"}},
                nlohmann::json{{"row", "text that says \"" + ids.a_slug + "\""}, {"where", "memories, plans, tasks, briefs, hook inputs, CLAUDE.md, index.json"},
                               {"why", "never rewritten; \"" + ids.a_slug + "\" and \"" + ids.a_slug + "/<key>\" resolve through rename_map"}},
            });
            std::int64_t renamed_repos = 0;
            for (const auto& repo : plan.repos)
            {
                renamed_repos += repo.new_key != repo.old_key ? 1 : 0;
            }
            std::int64_t moved_links = 0;
            for (const auto& link : plan.links)
            {
                moved_links += link.outcome == "moved" ? 1 : 0;
            }
            const std::int64_t expected = merge_count(plan);
            const std::string summary = std::format(
                "workspace \"{}\" is merged into \"{}\": {} row(s) move or change, {} name collision(s) kept both (renamed -from-{}), {} repo(s) ({} under a "
                "new key), {} member(s) united, {} link(s) kept and {} dropped; then the \"{}\" row is removed and its slug resolves to \"{}\"",
                ids.a_slug, ids.b_slug, expected, plan.renames.size(), ids.a_slug, plan.repos.size(), renamed_repos, plan.members.size(), moved_links,
                plan.links.size() - static_cast<std::size_t>(moved_links), ids.a_slug, ids.b_slug);
            nlohmann::json report{
                {"kind", kMergeWorkspaceKind},
                {"from", ids.a_slug},
                {"to", ids.b_slug},
                {"fromWorkspaceId", ids.a},
                {"toWorkspaceId", ids.b},
                {"summary", summary},
                {"counts", counts_json(plan)},
                {"moved", std::move(moved)},
                {"kept", std::move(kept)},
                {"collisions", std::move(collisions)},
                {"links", std::move(links)},
                {"repoLinks", std::move(repo_links)},
                {"sameNames", plan.same_names},
                {"cleanupNeeded", plan.cleanup},
                {"runningSessions", plan.running},
                {"manualSteps", nlohmann::json::array({"run kaarne setup in every checkout of \"" + ids.a_slug + "\" (hooks, CLAUDE.md, .mcp.json)",
                                                       "work through cleanupNeeded"})},
                {"rule", "content moves as it is; members are united with the higher role; links are united, a self-link or duplicate is dropped; "
                         "repo links move, a duplicate or a link to one of the merged workspace's own repos is dropped; a "
                         "setting (role default, agent profile, channel, brief, org chart, role policy, execution variant, role alias) or repo key that "
                         "both have is kept twice, " +
                             ids.a_slug + "'s renamed \"<name>-from-" + ids.a_slug + "\"; nothing is deleted but the \"" + ids.a_slug +
                             "\" row, after a count that it owns no row"},
                {"afterApply", "\"" + ids.a_slug + "\" resolves to \"" + ids.b_slug + "\"; the job's report gains `result` (what was renamed, the counts "
                                                                                     "before and after, the cleanup left); run kaarne setup"},
                {"pointOfNoReturn", "Point of no return: the apply step. After it the rows of \"" + ids.a_slug + "\" and \"" + ids.b_slug +
                                        "\" cannot be told apart and there is no inverse job; the only way back is to restore the database copy the "
                                        "job takes before its first write (backup_path), which loses everything written since."},
                {"readyToConfirm", plan.not_ready.empty()},
                {"notReady", plan.not_ready},
                {"reverse", nlohmann::json{{"how", "none: restore the database copy (backup_path) the job took before its first write"}}},
                {"expectedCount", expected},
            };
            std::vector<std::string> repos;
            for (const auto& repo : plan.repos)
            {
                repos.push_back(ids.a_slug + "/" + repo.old_key);
            }
            return JobDryRun{.report_json = report.dump(), .expected_count = expected, .repos = std::move(repos)};
        }

        // ---- the phases ------------------------------------------------------------------------------------------

        [[nodiscard]] std::expected<MergeWorkspaceParams, Error> merge_params(const JobContext& context)
        {
            return parse_merge_workspace_params(context.params_json);
        }

        [[nodiscard]] std::expected<nlohmann::json, Error> stored_report(Database& db, const JobContext& context)
        {
            auto row = get_job(db, context.job_id);
            if (!row)
            {
                return std::unexpected(row.error());
            }
            if (!*row)
            {
                return std::unexpected(merge_error("job " + context.job_id + " is gone"));
            }
            auto report = nlohmann::json::parse((*row)->report_json, nullptr, false);
            if (report.is_discarded() || !report.is_object())
            {
                return std::unexpected(merge_error("job " + context.job_id + " has no readable report"));
            }
            return report;
        }

        // The two ids the confirmed dry run recorded. While A exists its slug must still be `from`.
        [[nodiscard]] std::expected<Ids, Error> job_ids(Database& db, const JobContext& context)
        {
            auto params = merge_params(context);
            if (!params)
            {
                return std::unexpected(params.error());
            }
            auto report = stored_report(db, context);
            if (!report)
            {
                return std::unexpected(report.error());
            }
            const auto a = report->value("fromWorkspaceId", std::int64_t{0});
            const auto b = report->value("toWorkspaceId", std::int64_t{0});
            if (a == 0 || b == 0)
            {
                return std::unexpected(merge_error("the job's report names no workspace ids; create the job again"));
            }
            for (const auto& [id, slug] : {std::pair{a, params->from}, std::pair{b, params->to}})
            {
                std::optional<std::string> live;
                if (auto r = each(db, "SELECT slug FROM workspace WHERE workspace_id = ?1", {id}, [&live](const Statement& s) { live = s.column_text(0); });
                    !r)
                {
                    return std::unexpected(r.error());
                }
                if (live && *live != slug)
                {
                    return std::unexpected(merge_error("workspace " + std::to_string(id) + " is \"" + *live + "\" now, not \"" + slug +
                                                       "\"; nothing more was written"));
                }
                if (!live && id == b)
                {
                    return std::unexpected(merge_error("the target workspace \"" + slug + "\" is gone"));
                }
            }
            return Ids{.a = a, .b = b, .a_slug = params->from, .b_slug = params->to};
        }

        [[nodiscard]] std::expected<void, Error> record(Database& db, const JobContext& context, std::string_view key, const nlohmann::json& value)
        {
            auto set = set_job_report_section(db, context.job_id, key, value.dump());
            if (!set)
            {
                return std::unexpected(set.error());
            }
            if (!*set)
            {
                return std::unexpected(merge_error("the job row is not running"));
            }
            return {};
        }

        [[nodiscard]] std::expected<std::optional<std::string>, Error> phase_check(Database& db, const JobContext& context, const std::string&)
        {
            auto params = merge_params(context);
            if (!params)
            {
                return std::unexpected(params.error());
            }
            auto plan = plan_merge(db, *params);
            if (!plan)
            {
                return std::unexpected(plan.error());
            }
            if (!plan->not_ready.empty())
            {
                return std::unexpected(merge_error("not ready: " + plan->not_ready.front() + " (nothing was written)"));
            }
            return std::optional<std::string>{};
        }

        // content: one table at a time (the cursor is its index), kMergeBatchRows rows per batch.
        [[nodiscard]] std::expected<std::optional<std::string>, Error> phase_content(Database& db, const JobContext& context, const std::string& cursor)
        {
            auto ids = job_ids(db, context);
            if (!ids)
            {
                return std::unexpected(ids.error());
            }
            std::size_t index = cursor.empty() ? 0 : static_cast<std::size_t>(std::stoul(cursor));
            while (index < kContent.size())
            {
                const ContentTable& t = kContent[index];
                std::vector<std::string> keys;
                if (auto r = each(db,
                                  "SELECT " + std::string(t.pk) + " FROM " + std::string(t.table) + " WHERE workspace_id = ?1 ORDER BY " + std::string(t.pk) +
                                      " LIMIT " + std::to_string(kMergeBatchRows),
                                  {ids->a}, [&keys](const Statement& s) { keys.push_back(s.column_text(0)); });
                    !r)
                {
                    return std::unexpected(r.error());
                }
                if (keys.empty())
                {
                    ++index;
                    continue;
                }
                if (!t.mark.empty())
                {
                    for (const auto& key : keys)
                    {
                        if (auto marked = write_moved_mark(db, t.mark, key, ids->a_slug, ids->b_slug, context.job_id); !marked)
                        {
                            return std::unexpected(marked.error());
                        }
                    }
                }
                std::vector<Bind> binds{ids->b, ids->a};
                for (const auto& key : keys)
                {
                    binds.emplace_back(key);
                }
                if (auto r = exec(db,
                                  "UPDATE " + std::string(t.table) + " SET workspace_id = ?1 WHERE workspace_id = ?2 AND " + std::string(t.pk) + " IN (" +
                                      id_list_sql(keys.size(), 3) + ")",
                                  binds);
                    !r)
                {
                    return std::unexpected(r.error());
                }
                return std::optional<std::string>(std::to_string(index));
            }
            return std::optional<std::string>{};
        }

        [[nodiscard]] std::expected<std::optional<std::string>, Error> phase_members(Database& db, const JobContext& context, const std::string&)
        {
            auto ids = job_ids(db, context);
            if (!ids)
            {
                return std::unexpected(ids.error());
            }
            auto members = plan_members(db, *ids);
            if (!members)
            {
                return std::unexpected(members.error());
            }
            nlohmann::json applied = nlohmann::json::array();
            for (const auto& m : *members)
            {
                std::string outcome = "added";
                if (m.b_role.empty())
                {
                    if (auto r = exec(db, "INSERT INTO workspace_member (workspace_id, principal_id, role) VALUES (?1, ?2, ?3)", {ids->b, m.principal_id, m.a_role});
                        !r)
                    {
                        return std::unexpected(r.error());
                    }
                }
                else if (role_rank(m.a_role) > role_rank(m.b_role))
                {
                    outcome = "raised";
                    if (auto r = exec(db, "UPDATE workspace_member SET role = ?3 WHERE workspace_id = ?1 AND principal_id = ?2", {ids->b, m.principal_id, m.a_role});
                        !r)
                    {
                        return std::unexpected(r.error());
                    }
                }
                else
                {
                    outcome = "kept";
                }
                applied.push_back(nlohmann::json{{"principal", m.principal},
                                                 {"principalId", m.principal_id},
                                                 {"fromRole", m.a_role},
                                                 {"toRole", m.b_role.empty() ? nlohmann::json(nullptr) : nlohmann::json(m.b_role)},
                                                 {"outcome", outcome}});
            }
            if (auto r = exec(db, "DELETE FROM workspace_member WHERE workspace_id = ?1", {ids->a}); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = record(db, context, "appliedMembers", applied); !r)
            {
                return std::unexpected(r.error());
            }
            return std::optional<std::string>{};
        }

        [[nodiscard]] std::expected<std::optional<std::string>, Error> phase_links(Database& db, const JobContext& context, const std::string&)
        {
            auto ids = job_ids(db, context);
            if (!ids)
            {
                return std::unexpected(ids.error());
            }
            auto links = plan_links(db, *ids);
            if (!links)
            {
                return std::unexpected(links.error());
            }
            nlohmann::json applied = nlohmann::json::array();
            for (const auto& link : *links)
            {
                if (link.outcome == "moved")
                {
                    if (auto r = exec(db,
                                      "INSERT INTO workspace_link (from_workspace_id, to_workspace_id, created_by, created_at) VALUES (?3, ?4, "
                                      "(SELECT created_by FROM workspace_link WHERE from_workspace_id = ?1 AND to_workspace_id = ?2), "
                                      "(SELECT created_at FROM workspace_link WHERE from_workspace_id = ?1 AND to_workspace_id = ?2))",
                                      {link.from, link.to, link.new_from, link.new_to});
                        !r)
                    {
                        return std::unexpected(r.error());
                    }
                }
                applied.push_back(nlohmann::json{{"from", link.from}, {"to", link.to}, {"newFrom", link.new_from}, {"newTo", link.new_to}, {"outcome", link.outcome}});
            }
            if (auto r = exec(db, "DELETE FROM workspace_link WHERE from_workspace_id = ?1 OR to_workspace_id = ?1", {ids->a}); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = record(db, context, "appliedLinks", applied); !r)
            {
                return std::unexpected(r.error());
            }
            // The repo links, in the same transaction.
            auto repo_links = plan_repo_links(db, *ids);
            if (!repo_links)
            {
                return std::unexpected(repo_links.error());
            }
            nlohmann::json applied_repo_links = nlohmann::json::array();
            for (const auto& link : *repo_links)
            {
                if (link.outcome == "moved")
                {
                    if (auto r = exec(db,
                                      "INSERT INTO repo_link (from_workspace_id, to_repo_id, created_by, created_at) SELECT ?2, to_repo_id, created_by, "
                                      "created_at FROM repo_link WHERE from_workspace_id = ?1 AND to_repo_id = ?3",
                                      {ids->a, ids->b, link.repo_id});
                        !r)
                    {
                        return std::unexpected(r.error());
                    }
                }
                else if (link.from == ids->b)
                {
                    if (auto r = exec(db, "DELETE FROM repo_link WHERE from_workspace_id = ?1 AND to_repo_id = ?2", {ids->b, link.repo_id}); !r)
                    {
                        return std::unexpected(r.error());
                    }
                }
                applied_repo_links.push_back(
                    nlohmann::json{{"fromWorkspaceId", link.from}, {"repoId", link.repo_id}, {"newFrom", ids->b}, {"outcome", link.outcome}});
            }
            if (auto r = exec(db, "DELETE FROM repo_link WHERE from_workspace_id = ?1", {ids->a}); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = record(db, context, "appliedRepoLinks", applied_repo_links); !r)
            {
                return std::unexpected(r.error());
            }
            return std::optional<std::string>{};
        }

        [[nodiscard]] std::expected<std::optional<std::string>, Error> phase_settings(Database& db, const JobContext& context, const std::string&)
        {
            auto ids = job_ids(db, context);
            if (!ids)
            {
                return std::unexpected(ids.error());
            }
            auto renames = plan_renames(db, *ids);
            auto chart_a = default_chart(db, ids->a);
            auto chart_b = default_chart(db, ids->b);
            if (!renames || !chart_a || !chart_b)
            {
                return std::unexpected(!renames ? renames.error() : !chart_a ? chart_a.error() : chart_b.error());
            }
            nlohmann::json applied = nlohmann::json::array();
            for (const auto& r : *renames)
            {
                const KeyedTable& t = kKeyed[r.rule];
                if (auto done = exec(db,
                                     "UPDATE " + std::string(t.table) + " SET " + std::string(t.key) + " = ?3 WHERE workspace_id = ?1 AND " + std::string(t.key) +
                                         " = ?2" + partial_and(t),
                                     {ids->a, r.old_name, r.new_name});
                    !done)
                {
                    return std::unexpected(done.error());
                }
                applied.push_back(nlohmann::json{{"table", t.table}, {"from", r.old_name}, {"to", r.new_name}, {"incoming", r.incoming}, {"existing", r.existing}});
            }
            std::string cleared;
            if (!chart_a->empty() && !chart_b->empty())
            {
                if (auto done = exec(db, "UPDATE org_chart SET workspace_default = 0 WHERE workspace_id = ?1 AND workspace_default = 1", {ids->a}); !done)
                {
                    return std::unexpected(done.error());
                }
                cleared = *chart_a;
                for (const auto& r : *renames)
                {
                    if (kKeyed[r.rule].table == "org_chart" && r.old_name == *chart_a)
                    {
                        cleared = r.new_name;
                    }
                }
            }
            for (const auto& t : kKeyed)
            {
                if (auto done = exec(db, "UPDATE " + std::string(t.table) + " SET workspace_id = ?1 WHERE workspace_id = ?2", {ids->b, ids->a}); !done)
                {
                    return std::unexpected(done.error());
                }
            }
            if (auto done = record(db, context, "appliedRenames", applied); !done)
            {
                return std::unexpected(done.error());
            }
            if (auto done = record(db, context, "appliedDefaultChartCleared", cleared.empty() ? nlohmann::json(nullptr) : nlohmann::json(cleared)); !done)
            {
                return std::unexpected(done.error());
            }
            return std::optional<std::string>{};
        }

        [[nodiscard]] std::expected<std::optional<std::string>, Error> phase_repos(Database& db, const JobContext& context, const std::string&)
        {
            auto ids = job_ids(db, context);
            if (!ids)
            {
                return std::unexpected(ids.error());
            }
            auto repos = plan_repos(db, *ids);
            if (!repos)
            {
                return std::unexpected(repos.error());
            }
            // The slugs A answered to before (rename_map rows that lead to it): their "<slug>/<key>" names must lead to the
            // moved repo too, not to B's repo of the same key.
            std::vector<std::string> old_slugs{ids->a_slug};
            if (auto r = each(db, "SELECT DISTINCT old_value FROM rename_map WHERE kind = 'workspace_slug' AND workspace_id = ?1 ORDER BY old_value", {ids->a},
                              [&old_slugs](const Statement& s) { old_slugs.push_back(s.column_text(0)); });
                !r)
            {
                return std::unexpected(r.error());
            }
            const std::string now = utc_now();
            nlohmann::json applied = nlohmann::json::array();
            for (const auto& repo : *repos)
            {
                if (auto r = exec(db, "UPDATE repo SET workspace_id = ?1, repo_key = ?2 WHERE repo_id = ?3 AND workspace_id = ?4",
                                  {ids->b, repo.new_key, repo.repo_id, ids->a});
                    !r)
                {
                    return std::unexpected(r.error());
                }
                const std::string new_name = ids->b_slug + "/" + repo.new_key;
                nlohmann::json names = nlohmann::json::array();
                for (const auto& slug : old_slugs)
                {
                    // The current name always gets its row; an older slug only when the key changed (with the key unchanged
                    // the old slug row already leads to B, where the key finds this repo).
                    if (slug != ids->a_slug && repo.new_key == repo.old_key)
                    {
                        continue;
                    }
                    const std::string old_name = slug + "/" + repo.old_key;
                    auto added = add_rename(db, RenameMapEntry{.kind = "repo_name",
                                                               .old_value = old_name,
                                                               .new_value = new_name,
                                                               .workspace_id = ids->b,
                                                               .repo_id = repo.repo_id,
                                                               .job_id = context.job_id,
                                                               .created_at = now});
                    if (!added)
                    {
                        return std::unexpected(added.error());
                    }
                    names.push_back(old_name);
                }
                applied.push_back(nlohmann::json{{"repoId", repo.repo_id}, {"rootPath", repo.root_path}, {"from", ids->a_slug + "/" + repo.old_key},
                                                 {"to", new_name}, {"oldNames", std::move(names)}, {"keyChanged", repo.new_key != repo.old_key}});
            }
            if (auto r = record(db, context, "appliedRepos", applied); !r)
            {
                return std::unexpected(r.error());
            }
            return std::optional<std::string>{};
        }

        // A owns no row (counted in this transaction), its rename_map rows are re-pointed, the row is deleted, the slug row written.
        [[nodiscard]] std::expected<std::optional<std::string>, Error> phase_remove(Database& db, const JobContext& context, const std::string&)
        {
            auto ids = job_ids(db, context);
            if (!ids)
            {
                return std::unexpected(ids.error());
            }
            auto exists = count(db, "SELECT COUNT(*) FROM workspace WHERE workspace_id = ?1", {ids->a});
            if (!exists)
            {
                return std::unexpected(exists.error());
            }
            if (*exists == 0)
            {
                return std::optional<std::string>{}; // removed by an earlier run of this phase
            }
            // Content written into A while the job ran (after its content phase) is moved here, in this transaction, and
            // recorded: the result names it as a warning. Anything else left is a stop.
            nlohmann::json late = nlohmann::json::object();
            for (const auto& t : kContent)
            {
                std::vector<std::string> keys;
                if (auto r = each(db, "SELECT " + std::string(t.pk) + " FROM " + std::string(t.table) + " WHERE workspace_id = ?1 ORDER BY " + std::string(t.pk),
                                  {ids->a}, [&keys](const Statement& s) { keys.push_back(s.column_text(0)); });
                    !r)
                {
                    return std::unexpected(r.error());
                }
                if (keys.empty())
                {
                    continue;
                }
                for (const auto& key : keys)
                {
                    if (!t.mark.empty())
                    {
                        if (auto marked = write_moved_mark(db, t.mark, key, ids->a_slug, ids->b_slug, context.job_id); !marked)
                        {
                            return std::unexpected(marked.error());
                        }
                    }
                    if (auto r = exec(db, "UPDATE " + std::string(t.table) + " SET workspace_id = ?1 WHERE workspace_id = ?2 AND " + std::string(t.pk) + " = ?3",
                                      {ids->b, ids->a, key});
                        !r)
                    {
                        return std::unexpected(r.error());
                    }
                }
                late[std::string(t.table)] = keys.size();
            }
            auto left = rows_left(db, ids->a, false);
            if (!left)
            {
                return std::unexpected(left.error());
            }
            if (!left->empty())
            {
                return std::unexpected(merge_error("\"" + ids->a_slug + "\" still owns rows (" + join(*left, ", ") +
                                                   ") that are not content: something changed its settings, members, links or repos while the job "
                                                   "ran; nothing was removed. Stop it, then resume this job (the settings, members, links and repos "
                                                   "phases are not run again: move those rows by hand or restore the database copy)"));
            }
            if (!late.empty())
            {
                if (auto r = record(db, context, "appliedLateContent", late); !r)
                {
                    return std::unexpected(r.error());
                }
            }
            if (auto r = exec(db, "UPDATE rename_map SET workspace_id = ?1 WHERE workspace_id = ?2", {ids->b, ids->a}); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = exec(db, "DELETE FROM workspace WHERE workspace_id = ?1", {ids->a}); !r)
            {
                return std::unexpected(r.error());
            }
            auto added = add_rename(db, RenameMapEntry{.kind = "workspace_slug",
                                                       .old_value = ids->a_slug,
                                                       .new_value = ids->b_slug,
                                                       .workspace_id = ids->b,
                                                       .repo_id = std::nullopt,
                                                       .job_id = context.job_id,
                                                       .created_at = utc_now()});
            if (!added)
            {
                return std::unexpected(added.error());
            }
            return std::optional<std::string>{};
        }

        [[nodiscard]] std::expected<std::optional<std::string>, Error> phase_verify(Database& db, const JobContext& context, const std::string&)
        {
            auto ids = job_ids(db, context);
            if (!ids)
            {
                return std::unexpected(ids.error());
            }
            auto report = stored_report(db, context);
            if (!report)
            {
                return std::unexpected(report.error());
            }
            std::vector<std::string> problems;
            auto gone = count(db, "SELECT COUNT(*) FROM workspace WHERE workspace_id = ?1", {ids->a});
            auto left = rows_left(db, ids->a, true);
            auto slug = resolve_workspace_slug(db, ids->a_slug);
            if (!gone || !left || !slug)
            {
                return std::unexpected(!gone ? gone.error() : !left ? left.error() : slug.error());
            }
            if (*gone != 0)
            {
                problems.push_back("the \"" + ids->a_slug + "\" row is still there");
            }
            if (!left->empty())
            {
                problems.push_back("rows still carry the id of \"" + ids->a_slug + "\" (" + join(*left, ", ") + ")");
            }
            if (!*slug || (*slug)->workspace_id != ids->b)
            {
                problems.push_back("\"" + ids->a_slug + "\" does not resolve to \"" + ids->b_slug + "\"");
            }
            for (const auto& repo : report->value("appliedRepos", nlohmann::json::array()))
            {
                const auto repo_id = repo.value("repoId", std::int64_t{0});
                for (const auto& name : repo.value("oldNames", nlohmann::json::array()))
                {
                    auto resolved = resolve_repo_name(db, name.get<std::string>());
                    if (!resolved)
                    {
                        return std::unexpected(resolved.error());
                    }
                    if (!*resolved || (*resolved)->repo_id != repo_id)
                    {
                        problems.push_back("the old repo name \"" + name.get<std::string>() + "\" does not lead to repo " + std::to_string(repo_id));
                    }
                }
            }
            if (!problems.empty())
            {
                return std::unexpected(merge_error("verify: " + join(problems, "; ") + "; resume the job"));
            }
            // The honest result: what was really done, the counts before and after, the cleanup left.
            auto after = rows_per_table(db, ids->b);
            if (!after)
            {
                return std::unexpected(after.error());
            }
            const nlohmann::json counts = report->value("counts", nlohmann::json::object());
            nlohmann::json count_check = nlohmann::json::array();
            nlohmann::json warnings = nlohmann::json::array();
            std::int64_t written_map_rows = 1; // the workspace_slug row
            for (const auto& repo : report->value("appliedRepos", nlohmann::json::array()))
            {
                written_map_rows += static_cast<std::int64_t>(repo.value("oldNames", nlohmann::json::array()).size());
            }
            for (const auto& [table, n] : *after)
            {
                const auto& before = counts.contains(table) ? counts[table] : nlohmann::json::object();
                std::int64_t expected = before.value("toAfter", std::int64_t{0}) + (table == "rename_map" ? written_map_rows : 0);
                count_check.push_back(nlohmann::json{{"table", table},
                                                     {"fromBefore", before.value("from", std::int64_t{0})},
                                                     {"toBefore", before.value("to", std::int64_t{0})},
                                                     {"toAfter", n},
                                                     {"expected", expected},
                                                     {"fromAfter", 0}});
                if (n != expected)
                {
                    warnings.push_back(table + ": " + ids->b_slug + " has " + std::to_string(n) + " row(s), the dry run expected " + std::to_string(expected) +
                                       " -- written or removed by someone else while the job ran");
                }
            }
            if (report->contains("appliedLateContent"))
            {
                warnings.push_back("rows were written into \"" + ids->a_slug + "\" while the job ran and were moved at the end: " +
                                   (*report)["appliedLateContent"].dump());
            }
            const nlohmann::json renamed = report->value("appliedRenames", nlohmann::json::array());
            const nlohmann::json cleanup = report->value("cleanupNeeded", nlohmann::json::array());
            const nlohmann::json same = report->value("sameNames", nlohmann::json::array());
            nlohmann::json result{
                {"outcome", cleanup.empty() && same.empty() && warnings.empty() ? "merged" : "merged_cleanup_needed"},
                {"renamed", renamed},
                {"defaultChartCleared", report->value("appliedDefaultChartCleared", nlohmann::json(nullptr))},
                {"members", report->value("appliedMembers", nlohmann::json::array())},
                {"links", report->value("appliedLinks", nlohmann::json::array())},
                {"repoLinks", report->value("appliedRepoLinks", nlohmann::json::array())},
                {"repos", report->value("appliedRepos", nlohmann::json::array())},
                {"sameNames", same},
                {"cleanupNeeded", cleanup},
                {"countCheck", std::move(count_check)},
                {"warnings", std::move(warnings)},
                {"slug", "\"" + ids->a_slug + "\" now resolves to \"" + ids->b_slug + "\""},
                {"undo", "restore the database copy in the job's backup_path (loses everything written since)"},
            };
            if (auto r = record(db, context, "result", result); !r)
            {
                return std::unexpected(r.error());
            }
            return std::optional<std::string>{};
        }

        // The confirm gate (NameOps' shape): the first dry run always stores its report; the one a confirm runs
        // again refuses while the report says notReady.
        [[nodiscard]] std::expected<void, Error> gate(Database& db, const JobContext& context, const JobDryRun& dry)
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
                std::vector<std::string> reasons;
                for (const auto& reason : report.value("notReady", nlohmann::json::array()))
                {
                    reasons.push_back(reason.is_string() ? reason.get<std::string>() : reason.dump());
                }
                return std::unexpected(merge_error("not ready to confirm: " + join(reasons, "; ")));
            }
            return {};
        }
    } // namespace

    std::string merge_workspace_params_json(const MergeWorkspaceParams& params)
    {
        return nlohmann::json{{"from", params.from}, {"to", params.to}}.dump();
    }

    std::expected<MergeWorkspaceParams, Error> parse_merge_workspace_params(std::string_view params_json)
    {
        const auto json = nlohmann::json::parse(params_json, nullptr, false);
        if (json.is_discarded() || !json.is_object())
        {
            return std::unexpected(merge_error("params are not a JSON object"));
        }
        const auto text = [&json](const char* key) {
            return json.contains(key) && json[key].is_string() ? json[key].get<std::string>() : std::string{};
        };
        MergeWorkspaceParams params{.from = text("from"), .to = text("to")};
        if (!is_valid_slug(params.from) || !is_valid_slug(params.to))
        {
            return std::unexpected(merge_error("`from` and `to` must be workspace slugs (got \"" + params.from + "\" -> \"" + params.to + "\")"));
        }
        if (params.from == params.to)
        {
            return std::unexpected(merge_error("`from` and `to` are the same workspace"));
        }
        return params;
    }

    std::expected<JobDryRun, Error> merge_workspace_dry_run(Database& db, const MergeWorkspaceParams& params)
    {
        auto plan = plan_merge(db, params);
        if (!plan)
        {
            return std::unexpected(plan.error());
        }
        return merge_report(params, *plan);
    }

    JobKind merge_workspace_job_kind()
    {
        JobKind kind;
        kind.kind = std::string(kMergeWorkspaceKind);
        kind.dry_run = [](Database& db, const JobContext& context) -> std::expected<JobDryRun, Error> {
            auto params = merge_params(context);
            if (!params)
            {
                return std::unexpected(params.error());
            }
            auto dry = merge_workspace_dry_run(db, *params);
            if (!dry)
            {
                return std::unexpected(dry.error());
            }
            if (auto gated = gate(db, context, *dry); !gated)
            {
                return std::unexpected(gated.error());
            }
            return dry;
        };
        kind.phases.push_back(JobPhase{.name = "check", .writes = false, .run_batch = phase_check});
        kind.phases.push_back(JobPhase{.name = "content", .writes = true, .run_batch = phase_content});
        kind.phases.push_back(JobPhase{.name = "members", .writes = true, .run_batch = phase_members});
        kind.phases.push_back(JobPhase{.name = "links", .writes = true, .run_batch = phase_links});
        kind.phases.push_back(JobPhase{.name = "settings", .writes = true, .run_batch = phase_settings});
        kind.phases.push_back(JobPhase{.name = "repos", .writes = true, .run_batch = phase_repos});
        kind.phases.push_back(JobPhase{.name = "remove_workspace", .writes = true, .run_batch = phase_remove});
        kind.phases.push_back(JobPhase{.name = "verify", .writes = false, .run_batch = phase_verify});
        return kind;
    }

    std::span<const MergeTableRule> merge_workspace_rules()
    {
        static const std::vector<MergeTableRule> rules = [] {
            std::vector<MergeTableRule> out(kRules.begin(), kRules.end());
            out.push_back(kMapRule);
            return out;
        }();
        return rules;
    }

    std::string_view merge_rule_name(MergeRule rule)
    {
        switch (rule)
        {
        case MergeRule::Self:
            return "self";
        case MergeRule::Content:
            return "content";
        case MergeRule::Members:
            return "members";
        case MergeRule::Links:
            return "links";
        case MergeRule::KeepBoth:
            return "keep_both";
        case MergeRule::Repo:
            return "repo";
        case MergeRule::Map:
            return "map";
        }
        return "unknown";
    }
} // namespace kaarne::Storage
