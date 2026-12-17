// SPDX-License-Identifier: AGPL-3.0-or-later
// See MoveRoot.hpp.
#include "kaarne/Storage/MoveRoot.hpp"

#include "kaarne/Platform/PlatformName.hpp"
#include "kaarne/Storage/RenamePath.hpp"
#include "kaarne/Storage/RepoStore.hpp"
#include "kaarne/Storage/Staleness.hpp"
#include "kaarne/Storage/Statement.hpp"
#include "kaarne/Storage/TaskDeliverableStore.hpp"
#include "kaarne/Storage/WorkspaceStore.hpp"
#include "kaarne/Utf8Path.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <format>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

namespace kaarne::Storage
{
    namespace
    {
        [[nodiscard]] Error move_error(std::string message)
        {
            return Error{.code = 0, .message = "move_root: " + std::move(message)};
        }

        [[nodiscard]] bool path_exists(std::string_view path)
        {
            std::error_code ec;
            return !path.empty() && std::filesystem::exists(kaarne::path_from_utf8(path), ec) && !ec;
        }

        [[nodiscard]] bool is_absolute_path(std::string_view path)
        {
            // A drive path (D:/x, D:\x) or a rooted POSIX path; checked textually so the answer is the same on
            // every platform a test runs on.
            if (path.size() >= 3 && ((path[0] >= 'A' && path[0] <= 'Z') || (path[0] >= 'a' && path[0] <= 'z')) && path[1] == ':' &&
                (path[2] == '/' || path[2] == '\\'))
            {
                return true;
            }
            return !path.empty() && path.front() == '/';
        }

        [[nodiscard]] std::string last_component(std::string_view path)
        {
            while (!path.empty() && (path.back() == '/' || path.back() == '\\'))
            {
                path.remove_suffix(1);
            }
            const auto cut = path.find_last_of("/\\");
            return std::string(cut == std::string_view::npos ? path : path.substr(cut + 1));
        }

        [[nodiscard]] std::string forward_slashes(std::string text)
        {
            std::replace(text.begin(), text.end(), '\\', '/');
            while (text.size() > 1 && text.back() == '/')
            {
                text.pop_back();
            }
            return text;
        }

        [[nodiscard]] std::string ascii_lower(std::string text)
        {
            for (auto& c : text)
            {
                if (c >= 'A' && c <= 'Z')
                {
                    c = static_cast<char>(c - 'A' + 'a');
                }
            }
            return text;
        }

        // A LIKE pattern matching `text` literally ('!' escapes), lower-cased, '/'-separated.
        [[nodiscard]] std::string like_literal(std::string_view text)
        {
            std::string out;
            for (const char c : ascii_lower(forward_slashes(std::string(text))))
            {
                if (c == '%' || c == '_' || c == '!')
                {
                    out += '!';
                }
                out += c;
            }
            return out;
        }

        [[nodiscard]] std::string utc_now()
        {
            return std::format("{:%Y-%m-%d %H:%M:%S}", std::chrono::floor<std::chrono::seconds>(std::chrono::system_clock::now()));
        }

        // ---- the pairs -------------------------------------------------------------------------------------

        struct Pair
        {
            std::string from;
            std::string to;
            bool kaarne_owned = false;
            std::string root_name; // the Kaarne root it lies under; "" for an owner pair
            // pending (from there, to not), done (to there, from not), absent (neither), collision (both)
            std::string state;
            std::string reason; // MoveRootPair::reason
        };

        [[nodiscard]] std::string pair_state(const MoveRootPair& pair)
        {
            const bool from_there = path_exists(pair.from);
            const bool to_there = path_exists(pair.to);
            if (from_there && to_there)
            {
                return "collision";
            }
            if (from_there)
            {
                return "pending";
            }
            return to_there ? "done" : "absent";
        }

        // Every pair (main first, then `folders`), classified and with its state on disk now.
        [[nodiscard]] std::vector<Pair> classify_pairs(const MoveRootParams& params)
        {
            std::vector<MoveRootPair> all{{params.from, params.to}};
            all.insert(all.end(), params.folders.begin(), params.folders.end());
            std::vector<Pair> out;
            for (const auto& raw : all)
            {
                Pair pair{.from = raw.from, .to = raw.to, .state = pair_state(raw), .reason = raw.reason};
                for (const auto& root : params.kaarne_roots)
                {
                    if (rebase_path_prefix(raw.from, root.path, root.path))
                    {
                        pair.kaarne_owned = true;
                        pair.root_name = root.name;
                        break;
                    }
                }
                out.push_back(std::move(pair));
            }
            return out;
        }

        // A stored path under one of the pairs: its rewritten spelling, by the LONGEST matching `from`.
        struct Rebased
        {
            std::string path;
            const Pair* pair = nullptr;
        };

        [[nodiscard]] std::optional<Rebased> rebase_by_pairs(std::string_view path, const std::vector<Pair>& pairs)
        {
            std::optional<Rebased> best;
            std::size_t best_length = 0;
            for (const auto& pair : pairs)
            {
                if (auto rebased = rebase_path_prefix(path, pair.from, pair.to); rebased && (!best || pair.from.size() > best_length))
                {
                    best = Rebased{.path = std::move(*rebased), .pair = &pair};
                    best_length = pair.from.size();
                }
            }
            return best;
        }

        // Will the rewritten path exist once every rename of the job (Kaarne's and the user's) is done: it is
        // there now, or it is still at its old place under a folder whose rename is pending.
        [[nodiscard]] bool will_exist(std::string_view old_path, const Rebased& rebased)
        {
            return path_exists(rebased.path) || (rebased.pair->state == "pending" && path_exists(old_path));
        }

        // ---- the dependent columns ----------------------------------------------------------------------------

        struct Column
        {
            std::string name;
            bool json_array = false; // a JSON array of path strings (session_report.evidence_paths)
        };

        struct Table
        {
            std::string table;
            std::string key; // a TEXT primary key: the batch cursor
            std::vector<Column> columns;
        };

        [[nodiscard]] const std::vector<Table>& dependent_tables()
        {
            static const std::vector<Table> tables{
                Table{.table = "agent_session", .key = "session_id", .columns = {{.name = "working_dir"}}},
                Table{.table = "build_job", .key = "job_id", .columns = {{.name = "working_dir"}, {.name = "log_path"}, {.name = "image_path"}}},
                Table{.table = "gate_attestation", .key = "attestation_id", .columns = {{.name = "log_path"}}},
                Table{.table = "session_report", .key = "report_id", .columns = {{.name = "gate_log"}, {.name = "evidence_paths", .json_array = true}}},
                // A plan's doc_path is an absolute path for the docs kept outside a repo (e.g. under a drafts folder); a
                // vault-relative value never matches a pair (rebase_path_prefix needs an absolute prefix) and stays as it is.
                Table{.table = "plan", .key = "plan_id", .columns = {{.name = "doc_path"}}},
            };
            return tables;
        }

        // SELECT key, columns... of the rows that MAY hold a path under a pair (a cheap superset; the exact
        // match is rebase_path_prefix's), key > `after`, key order, at most `limit` rows (0 = all).
        struct RowRead
        {
            std::string key;
            std::vector<std::optional<std::string>> values;
        };

        [[nodiscard]] std::expected<std::vector<RowRead>, Error> read_candidate_rows(
            Database& db, const Table& table, const std::vector<Pair>& pairs, std::string_view after, int limit)
        {
            std::string sql = "SELECT " + table.key;
            for (const auto& column : table.columns)
            {
                sql += ", " + column.name;
            }
            sql += " FROM " + table.table + " WHERE " + table.key + " > ?1 AND (";
            std::vector<std::string> patterns;
            bool first = true;
            for (const auto& column : table.columns)
            {
                // Backslashes folded to '/' (a JSON array stores each one doubled), lower-cased both sides.
                const std::string folded = column.json_array
                    ? "lower(replace(replace(" + column.name + ", '\\\\', '/'), '\\', '/'))"
                    : "lower(replace(" + column.name + ", '\\', '/'))";
                for (const auto& pair : pairs)
                {
                    patterns.push_back(column.json_array ? "%" + like_literal(pair.from) + "%" : like_literal(pair.from) + "%");
                    sql += std::string(first ? "" : " OR ") + "(" + column.name + " IS NOT NULL AND " + folded + " LIKE ?" +
                           std::to_string(patterns.size() + 1) + " ESCAPE '!')";
                    first = false;
                }
            }
            sql += ") ORDER BY " + table.key;
            if (limit > 0)
            {
                sql += " LIMIT " + std::to_string(limit);
            }
            auto stmt = Statement::create(db, sql);
            if (!stmt)
            {
                return std::unexpected(stmt.error());
            }
            if (auto r = stmt->bind(1, after); !r)
            {
                return std::unexpected(r.error());
            }
            for (std::size_t i = 0; i < patterns.size(); ++i)
            {
                if (auto r = stmt->bind(static_cast<int>(i + 2), std::string_view(patterns[i])); !r)
                {
                    return std::unexpected(r.error());
                }
            }
            std::vector<RowRead> rows;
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
                RowRead read{.key = stmt->column_text(0)};
                for (std::size_t i = 0; i < table.columns.size(); ++i)
                {
                    const int index = static_cast<int>(i + 1);
                    read.values.push_back(stmt->column_is_null(index) ? std::nullopt : std::optional<std::string>(stmt->column_text(index)));
                }
                rows.push_back(std::move(read));
            }
            return rows;
        }

        // One column value: how many paths in it lie under a pair, how many of those are rewritten (the new
        // path will exist / exists), and the rewritten value (nullopt = unchanged).
        struct ValuePlan
        {
            int matching = 0;
            int rewritten = 0;
            std::optional<std::string> new_value;
        };

        // `probe(old, rebased)` decides whether one path is rewritten: will_exist in the dry run, the plain
        // existence of the new path while applying (every rename is done by then).
        using Probe = std::function<bool(std::string_view old_path, const Rebased& rebased)>;

        [[nodiscard]] ValuePlan plan_value(const Column& column, const std::string& value, const std::vector<Pair>& pairs, const Probe& probe)
        {
            ValuePlan plan;
            if (!column.json_array)
            {
                if (auto rebased = rebase_by_pairs(value, pairs))
                {
                    ++plan.matching;
                    if (probe(value, *rebased))
                    {
                        ++plan.rewritten;
                        plan.new_value = rebased->path;
                    }
                }
                return plan;
            }
            auto parsed = nlohmann::json::parse(value, nullptr, false);
            if (parsed.is_discarded() || !parsed.is_array())
            {
                return plan; // not the shape this column stores: left as it is
            }
            bool changed = false;
            for (auto& element : parsed)
            {
                if (!element.is_string())
                {
                    continue;
                }
                const std::string text = element.get<std::string>();
                if (auto rebased = rebase_by_pairs(text, pairs))
                {
                    ++plan.matching;
                    if (probe(text, *rebased))
                    {
                        ++plan.rewritten;
                        element = rebased->path;
                        changed = true;
                    }
                }
            }
            if (changed)
            {
                plan.new_value = parsed.dump();
            }
            return plan;
        }

        // ---- the link texts (the link pass) --------------------------------------------------------

        // The two link tables: their key columns before target_kind (both keys go on target_kind, relation, target_id).
        struct LinkTable
        {
            std::string table;
            std::vector<std::string> owner_columns;
        };

        [[nodiscard]] const std::vector<LinkTable>& link_tables()
        {
            static const std::vector<LinkTable> tables{
                LinkTable{.table = "memory_link", .owner_columns = {"memory_id"}},
                LinkTable{.table = "work_link", .owner_columns = {"owner_kind", "owner_id"}},
            };
            return tables;
        }

        // One link row whose text lies under a pair.
        struct LinkChange
        {
            const LinkTable* table = nullptr;
            std::vector<std::string> key; // the owner columns' values, target_kind, relation
            std::string old_target;
            std::string new_target;
            const Pair* pair = nullptr;
            bool merge = false; // a row with the new text is there already (or an earlier change makes it): this one is dropped
        };

        [[nodiscard]] std::string link_owner(const LinkChange& change)
        {
            std::string owner;
            for (std::size_t i = 0; i < change.table->owner_columns.size(); ++i)
            {
                owner += (i == 0 ? "" : ":") + change.key[i];
            }
            return owner;
        }

        [[nodiscard]] nlohmann::json link_change_json(const LinkChange& change)
        {
            const std::size_t owners = change.table->owner_columns.size();
            return nlohmann::json{{"table", change.table->table},       {"owner", link_owner(change)}, {"targetKind", change.key[owners]},
                                  {"relation", change.key[owners + 1]}, {"from", change.old_target},   {"to", change.new_target},
                                  {"outcome", change.merge ? "merged" : "rewritten"}};
        }

        // Every link row of kind file or path whose text lies under a pair, with its new text, in table and key
        // order. Read-only. `pairs` must outlive the result.
        [[nodiscard]] std::expected<std::vector<LinkChange>, Error> link_changes(Database& db, const std::vector<Pair>& pairs)
        {
            std::vector<LinkChange> changes;
            for (const auto& table : link_tables())
            {
                std::string columns;
                for (const auto& column : table.owner_columns)
                {
                    columns += column + ", ";
                }
                columns += "target_kind, relation, target_id";
                auto stmt =
                    Statement::create(db, "SELECT " + columns + " FROM " + table.table + " WHERE target_kind IN ('file', 'path') ORDER BY " + columns);
                if (!stmt)
                {
                    return std::unexpected(stmt.error());
                }
                const int key_columns = static_cast<int>(table.owner_columns.size()) + 2;
                std::set<std::vector<std::string>> taken; // key + text of every row: what a new text would collide with
                const std::size_t first = changes.size();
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
                    LinkChange change{.table = &table};
                    for (int i = 0; i < key_columns; ++i)
                    {
                        change.key.push_back(stmt->column_text(i));
                    }
                    change.old_target = stmt->column_text(key_columns);
                    auto full = change.key;
                    full.push_back(change.old_target);
                    taken.insert(std::move(full));
                    if (auto rebased = rebase_by_pairs(change.old_target, pairs))
                    {
                        change.new_target = std::move(rebased->path);
                        change.pair = rebased->pair;
                        changes.push_back(std::move(change));
                    }
                }
                for (std::size_t i = first; i < changes.size(); ++i)
                {
                    auto full = changes[i].key;
                    full.push_back(changes[i].new_target);
                    changes[i].merge = !taken.insert(std::move(full)).second;
                }
            }
            return changes;
        }

        [[nodiscard]] std::expected<void, Error> apply_link_change(Database& db, const LinkChange& change)
        {
            std::string where;
            int index = 0;
            for (const auto& column : change.table->owner_columns)
            {
                where += column + " = ?" + std::to_string(++index) + " AND ";
            }
            where += "target_kind = ?" + std::to_string(index + 1) + " AND relation = ?" + std::to_string(index + 2) + " AND target_id = ?" +
                     std::to_string(index + 3);
            std::vector<std::string> values = change.key;
            values.push_back(change.old_target);
            std::string sql;
            if (change.merge)
            {
                sql = "DELETE FROM " + change.table->table + " WHERE " + where;
            }
            else
            {
                sql = "UPDATE " + change.table->table + " SET target_id = ?" + std::to_string(index + 4) + " WHERE " + where;
                values.push_back(change.new_target);
            }
            auto stmt = Statement::create(db, sql);
            if (!stmt)
            {
                return std::unexpected(stmt.error());
            }
            for (std::size_t i = 0; i < values.size(); ++i)
            {
                if (auto r = stmt->bind(static_cast<int>(i + 1), std::string_view(values[i])); !r)
                {
                    return std::unexpected(r.error());
                }
            }
            if (auto r = stmt->step(); !r)
            {
                return std::unexpected(r.error());
            }
            return {};
        }

        // ---- the deliverable paths -----------------------------------------------------------------

        // One LISTED task_deliverable row whose path lies under a pair.
        struct DeliverableChange
        {
            std::string task_id;
            std::string old_path;
            std::string new_path;
            const Pair* pair = nullptr;
            // "" = rewritten. "listed" | "removed" = a CONFLICT: a row of the same task holds the new path already (or a row
            // this job moves there first): both rows are left exactly as they are and the row is reported.
            std::string twin;
            nlohmann::json row; // the moving row as it was (the audit of a rewrite)

            [[nodiscard]] bool conflict() const { return !twin.empty(); }
        };

        struct DeliverablePlan
        {
            std::vector<DeliverableChange> changes; // rewrites and conflicts, (task_id, path) order
            // A new path that is the old path of another moving row (pairs chained a -> b, b/x -> c): refused, never
            // half-applied.
            std::vector<std::string> chained;

            [[nodiscard]] std::int64_t rewrites() const
            {
                return static_cast<std::int64_t>(std::ranges::count_if(changes, [](const DeliverableChange& c) { return !c.conflict(); }));
            }
            [[nodiscard]] std::int64_t conflicts() const { return static_cast<std::int64_t>(changes.size()) - rewrites(); }
        };

        [[nodiscard]] nlohmann::json deliverable_row_json(const StoredTaskDeliverable& row)
        {
            nlohmann::json out{{"task", row.task_id},
                               {"path", row.path},
                               {"kind", row.kind},
                               {"ordinal", row.ordinal},
                               {"declaredBy", row.declared_by},
                               {"declaredAt", row.declared_at},
                               {"source", row.source}};
            if (row.title)
            {
                out["title"] = *row.title;
            }
            if (row.repo_id)
            {
                out["repoId"] = *row.repo_id;
                out["repoPath"] = row.repo_path;
            }
            if (row.size_bytes)
            {
                out["bytes"] = *row.size_bytes;
            }
            if (!row.sha256.empty())
            {
                out["sha256"] = row.sha256;
            }
            if (row.modified_ns)
            {
                out["modifiedNs"] = *row.modified_ns;
            }
            if (row.entry_count)
            {
                out["entries"] = *row.entry_count;
            }
            return out;
        }

        // A rewrite: {task, from, to, outcome "rewritten", row}. A conflict: {task, from, to, outcome "conflict", twin}.
        [[nodiscard]] nlohmann::json deliverable_change_json(const DeliverableChange& change)
        {
            nlohmann::json out{{"task", change.task_id}, {"from", change.old_path}, {"to", change.new_path}};
            if (change.conflict())
            {
                out["outcome"] = "conflict";
                out["twin"] = change.twin;
            }
            else
            {
                out["outcome"] = "rewritten";
                out["row"] = change.row;
            }
            return out;
        }

        [[nodiscard]] std::string conflict_key(std::string_view task_id, std::string_view old_path)
        {
            return std::string(task_id) + "|" + std::string(old_path);
        }

        // Every listed deliverable under a pair, with its new path, in (task_id, path) order: a rewrite, or a conflict
        // when a row of the same task holds the new path (the primary key, exact text). Read-only. `pairs` must outlive
        // the result.
        [[nodiscard]] std::expected<DeliverablePlan, Error> deliverable_changes(Database& db, const std::vector<Pair>& pairs)
        {
            auto rows = list_all_task_deliverable_rows(db);
            if (!rows)
            {
                return std::unexpected(rows.error());
            }
            using Key = std::pair<std::string, std::string>; // task_id, path
            // Who holds a key once the rewrites so far are applied: true = a listed row, false = a removed one.
            std::map<Key, bool> holder;
            for (const auto& row : *rows)
            {
                holder[{row.task_id, row.path}] = !row.removed();
            }
            struct Candidate
            {
                const StoredTaskDeliverable* row;
                Rebased rebased;
            };
            std::vector<Candidate> candidates;
            std::set<Key> moving;
            for (const auto& row : *rows)
            {
                if (row.removed())
                {
                    continue; // a removed row records where it was declared; it is not listed or measured
                }
                if (auto rebased = rebase_by_pairs(row.path, pairs))
                {
                    moving.insert({row.task_id, row.path});
                    candidates.push_back(Candidate{.row = &row, .rebased = std::move(*rebased)});
                }
            }
            DeliverablePlan plan;
            for (const auto& candidate : candidates)
            {
                const auto& row = *candidate.row;
                const Key new_key{row.task_id, candidate.rebased.path};
                if (moving.contains(new_key))
                {
                    plan.chained.push_back("task " + row.task_id + ": \"" + row.path + "\" would move to \"" + candidate.rebased.path +
                                           "\", the old path of another moving deliverable");
                    continue;
                }
                DeliverableChange change{.task_id = row.task_id,
                                         .old_path = row.path,
                                         .new_path = candidate.rebased.path,
                                         .pair = candidate.rebased.pair,
                                         .row = deliverable_row_json(row)};
                if (const auto held = holder.find(new_key); held != holder.end())
                {
                    change.twin = held->second ? "listed" : "removed";
                }
                else
                {
                    holder[new_key] = true;
                }
                plan.changes.push_back(std::move(change));
            }
            return plan;
        }

        constexpr std::string_view kDeliverableRule =
            "task_deliverable.path of every LISTED row under an old prefix: the prefix text is replaced by the new one, the rest is kept, "
            "whether or not the file is there (newPathMissing counts those); only the path is written -- the measures, repo_id / repo_path, "
            "title, ordinal and declaration stay; removed rows are not moved; a row whose new path a row of its task holds already (listed "
            "or removed, or a row this job moves there first) is a CONFLICT: both rows are left exactly as they are and it is listed with its "
            "twin; the expected count is the rewrite count; one audit entry per rewritten row in the job report (\"deliverables\"); a "
            "second run rewrites nothing and reports the same conflicts";

        // The dry run's section for the deliverables: the rewrite and conflict counts in all and per pair, the first rows
        // of each listed.
        [[nodiscard]] nlohmann::json deliverable_section(const DeliverablePlan& plan, const std::vector<Pair>& pairs)
        {
            struct Counts
            {
                std::int64_t rewrite = 0;
                std::int64_t conflict_listed = 0;
                std::int64_t conflict_removed = 0;
                std::int64_t new_path_missing = 0;

                [[nodiscard]] nlohmann::json json() const
                {
                    return nlohmann::json{{"rewrite", rewrite},
                                          {"conflict", conflict_listed + conflict_removed},
                                          {"conflictListed", conflict_listed},
                                          {"conflictRemoved", conflict_removed},
                                          {"newPathMissing", new_path_missing}};
                }
            };
            std::map<const Pair*, Counts> counts; // nullptr = all
            nlohmann::json listed = nlohmann::json::array();
            nlohmann::json conflicts = nlohmann::json::array();
            for (const auto& change : plan.changes)
            {
                const bool missing = !change.conflict() && !will_exist(change.old_path, Rebased{.path = change.new_path, .pair = change.pair});
                for (const Pair* pair : {static_cast<const Pair*>(nullptr), change.pair})
                {
                    auto& cell = counts[pair];
                    cell.rewrite += change.conflict() ? 0 : 1;
                    cell.conflict_listed += change.twin == "listed" ? 1 : 0;
                    cell.conflict_removed += change.twin == "removed" ? 1 : 0;
                    cell.new_path_missing += missing ? 1 : 0;
                }
                auto& list = change.conflict() ? conflicts : listed;
                if (list.size() < static_cast<std::size_t>(kMoveRootListedLinks))
                {
                    list.push_back(deliverable_change_json(change));
                }
            }
            nlohmann::json by_prefix = nlohmann::json::array();
            for (const auto& pair : pairs)
            {
                nlohmann::json entry = counts[&pair].json();
                entry["from"] = pair.from;
                entry["to"] = pair.to;
                entry["state"] = pair.state;
                by_prefix.push_back(std::move(entry));
            }
            nlohmann::json section = counts[nullptr].json();
            section["byPrefix"] = std::move(by_prefix);
            section["listed"] = std::move(listed);
            section["conflicts"] = std::move(conflicts);
            section["listedCap"] = kMoveRootListedLinks;
            section["chained"] = plan.chained;
            section["rule"] = kDeliverableRule;
            return section;
        }

        [[nodiscard]] std::string chained_reason(const DeliverablePlan& plan)
        {
            return std::to_string(plan.chained.size()) + " deliverable path(s) would move onto the old path of another moving one (first: " +
                   plan.chained.front() + "): run the moves one by one";
        }

        // ---- the repos ------------------------------------------------------------------------------------------

        struct RepoMove
        {
            LocalRootRebase rebase;
            const Pair* pair = nullptr;
        };

        // Every repo under a pair, by its longest matching pair, in repo_id order.
        [[nodiscard]] std::expected<std::vector<RepoMove>, Error> repo_moves(Database& db, const std::vector<Pair>& pairs)
        {
            std::map<std::int64_t, RepoMove> by_repo;
            for (const auto& pair : pairs)
            {
                auto rebases = list_local_root_rebases(db, pair.from, pair.to);
                if (!rebases)
                {
                    return std::unexpected(rebases.error());
                }
                for (auto& rebase : *rebases)
                {
                    auto found = by_repo.find(rebase.repo_id);
                    if (found == by_repo.end() || found->second.pair->from.size() < pair.from.size())
                    {
                        by_repo[rebase.repo_id] = RepoMove{.rebase = std::move(rebase), .pair = &pair};
                    }
                }
            }
            std::vector<RepoMove> out;
            for (auto& [id, move] : by_repo)
            {
                out.push_back(std::move(move));
            }
            return out;
        }

        [[nodiscard]] std::expected<std::vector<std::string>, Error> repo_file_paths(Database& db, std::int64_t repo_id)
        {
            auto stmt = Statement::create(db, "SELECT path FROM file WHERE repo_id = ?1 ORDER BY path");
            if (!stmt)
            {
                return std::unexpected(stmt.error());
            }
            if (auto r = stmt->bind(1, repo_id); !r)
            {
                return std::unexpected(r.error());
            }
            std::vector<std::string> paths;
            while (true)
            {
                auto row = stmt->step();
                if (!row)
                {
                    return std::unexpected(row.error());
                }
                if (!*row)
                {
                    return paths;
                }
                paths.push_back(stmt->column_text(0));
            }
        }

        // ---- the report pieces that only inform ----------------------------------------------------------------------

        [[nodiscard]] std::expected<std::vector<std::string>, Error> running_sessions_under(Database& db, const std::vector<Pair>& pairs,
                                                                                            nlohmann::json& out)
        {
            std::vector<std::string> ids;
            auto stmt = Statement::create(db, "SELECT session_id, working_dir FROM agent_session WHERE status = 'running' AND working_dir IS NOT NULL "
                                              "ORDER BY session_id");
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
                    return ids;
                }
                const std::string working_dir = stmt->column_text(1);
                if (rebase_by_pairs(working_dir, pairs))
                {
                    ids.push_back(stmt->column_text(0));
                    out.push_back(nlohmann::json{{"session", stmt->column_text(0)}, {"workingDir", working_dir}});
                }
            }
        }

        // The workspace links of the re-rooted repos' workspaces: listed, never changed by move_root.
        [[nodiscard]] std::expected<nlohmann::json, Error> workspace_links_of(Database& db, const std::vector<RepoMove>& moves)
        {
            std::set<std::int64_t> workspace_ids;
            for (const auto& move : moves)
            {
                auto stmt = Statement::create(db, "SELECT workspace_id FROM repo WHERE repo_id = ?1 AND workspace_id IS NOT NULL");
                if (!stmt)
                {
                    return std::unexpected(stmt.error());
                }
                if (auto r = stmt->bind(1, move.rebase.repo_id); !r)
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
                    workspace_ids.insert(stmt->column_int64(0));
                }
            }
            nlohmann::json links = nlohmann::json::array();
            if (workspace_ids.empty())
            {
                return links;
            }
            auto stmt = Statement::create(db, "SELECT l.from_workspace_id, l.to_workspace_id, a.slug, b.slug FROM workspace_link l "
                                              "JOIN workspace a ON a.workspace_id = l.from_workspace_id "
                                              "JOIN workspace b ON b.workspace_id = l.to_workspace_id ORDER BY a.slug, b.slug");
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
                    return links;
                }
                if (workspace_ids.contains(stmt->column_int64(0)) || workspace_ids.contains(stmt->column_int64(1)))
                {
                    links.push_back(nlohmann::json{{"from", stmt->column_text(2)}, {"to", stmt->column_text(3)}});
                }
            }
        }

        // Plan docPaths are vault-relative ("Kaarne/Plans/..."): they follow the vault folder's NAME, which is the
        // user's. Counted for a pair whose last component changes; never rewritten here.
        [[nodiscard]] std::expected<std::int64_t, Error> doc_paths_starting_with(Database& db, const std::string& first_component)
        {
            auto stmt = Statement::create(db, "SELECT COUNT(*) FROM plan WHERE doc_path LIKE ?1 ESCAPE '!'");
            if (!stmt)
            {
                return std::unexpected(stmt.error());
            }
            std::string pattern;
            for (const char c : first_component)
            {
                if (c == '%' || c == '_' || c == '!')
                {
                    pattern += '!';
                }
                pattern += c;
            }
            pattern += "/%";
            if (auto r = stmt->bind(1, std::string_view(pattern)); !r)
            {
                return std::unexpected(r.error());
            }
            auto row = stmt->step();
            if (!row)
            {
                return std::unexpected(row.error());
            }
            return *row ? stmt->column_int64(0) : 0;
        }

        // The step the user types: `move` with backslashes on Windows, `mv` elsewhere.
        [[nodiscard]] std::string owner_step(const Pair& pair)
        {
            constexpr bool windows = std::string_view(kaarne::Platform::platform_name()) == "windows";
            const auto native = [](std::string text) {
                std::replace(text.begin(), text.end(), '/', '\\');
                return text;
            };
            const std::string command = windows ? "move \"" + native(pair.from) + "\" \"" + native(pair.to) + "\""
                                                : "mv \"" + pair.from + "\" \"" + pair.to + "\"";
            return "rename \"" + pair.from + "\" to \"" + pair.to + "\" yourself (" + command +
                   "), with every session and the Kaarne daemon stopped; then confirm the job again";
        }

        // The dry run plus the reasons the job may not be confirmed yet.
        struct DryRunResult
        {
            JobDryRun dry;
            std::vector<std::string> not_ready;
        };

        constexpr std::string_view kLinkRule =
            "memory_link / work_link target_id of kind file|path under an old prefix: the prefix text is replaced by the new one, the rest "
            "is kept, whether or not the file is there (newPathMissing counts those); a row whose rewritten twin exists is dropped "
            "(merged); one audit entry per changed row in the job report (\"links\"); a second run changes nothing";

        // The dry run of a pass for folders that have moved (rewriteLinks and/or rewriteDeliverables): the link texts
        // and/or the deliverable paths under each pair, and nothing else. A pair is ready once its folder IS moved (the
        // new place is there, the old one is not).
        [[nodiscard]] std::expected<DryRunResult, Error> pass_dry_run(Database& db, const MoveRootParams& params)
        {
            const std::vector<Pair> pairs = classify_pairs(params);
            auto changes = params.rewrite_links ? link_changes(db, pairs) : std::expected<std::vector<LinkChange>, Error>(std::vector<LinkChange>{});
            if (!changes)
            {
                return std::unexpected(changes.error());
            }
            struct Counts
            {
                std::int64_t count = 0;
                std::int64_t merge = 0;
                std::int64_t new_path_missing = 0;

                [[nodiscard]] nlohmann::json json() const
                {
                    return nlohmann::json{{"count", count}, {"rewrite", count - merge}, {"merge", merge}, {"newPathMissing", new_path_missing}};
                }
            };
            std::map<std::pair<const Pair*, std::string>, Counts> counts; // pair (nullptr = all) x table ("" = both)
            nlohmann::json listed = nlohmann::json::array();
            for (const auto& change : *changes)
            {
                const bool missing = !path_exists(change.new_target);
                for (const Pair* pair : {static_cast<const Pair*>(nullptr), change.pair})
                {
                    for (const std::string& table : {std::string{}, change.table->table})
                    {
                        auto& cell = counts[{pair, table}];
                        ++cell.count;
                        cell.merge += change.merge ? 1 : 0;
                        cell.new_path_missing += missing ? 1 : 0;
                    }
                }
                if (listed.size() < static_cast<std::size_t>(kMoveRootListedLinks))
                {
                    listed.push_back(link_change_json(change));
                }
            }
            const auto by_table = [&counts](const Pair* pair) {
                nlohmann::json out = nlohmann::json::object();
                for (const auto& table : link_tables())
                {
                    out[table.table] = counts[{pair, table.table}].json();
                }
                return out;
            };

            DryRunResult result;
            nlohmann::json by_prefix = nlohmann::json::array();
            for (const auto& pair : pairs)
            {
                nlohmann::json entry = counts[{&pair, std::string{}}].json();
                entry["from"] = pair.from;
                entry["to"] = pair.to;
                entry["state"] = pair.state;
                entry["byTable"] = by_table(&pair);
                by_prefix.push_back(std::move(entry));
                const std::string pass = params.rewrite_links ? "the link pass" : "the deliverable pass";
                if (pair.state == "collision")
                {
                    result.not_ready.push_back("both \"" + pair.from + "\" and \"" + pair.to + "\" exist: " + pass +
                                               " rewrites the paths of a folder that has moved; move the old one away first");
                }
                else if (pair.state != "done")
                {
                    result.not_ready.push_back("\"" + pair.from + "\" has not moved to \"" + pair.to + "\" (" +
                                               (pair.state == "pending" ? "it is still at its old place" : "neither folder exists") + "): run " +
                                               pass + " after the move");
                }
            }
            nlohmann::json link_rewrite = counts[{nullptr, std::string{}}].json();
            link_rewrite["byTable"] = by_table(nullptr);
            link_rewrite["byPrefix"] = std::move(by_prefix);
            link_rewrite["listed"] = std::move(listed);
            link_rewrite["listedCap"] = kMoveRootListedLinks;
            link_rewrite["rule"] = kLinkRule;

            auto expected = static_cast<std::int64_t>(changes->size());
            nlohmann::json report{{"kind", kMoveRootKind}, {"from", params.from}, {"to", params.to}};
            if (params.rewrite_links && params.rewrite_deliverables)
            {
                report["mode"] = "rewrite_links+rewrite_deliverables";
                report["modeRule"] = "the link pass and the deliverable pass alone: no folder is renamed, no repo re-rooted, no other stored path "
                                     "rewritten, no rename_map row written";
            }
            else if (params.rewrite_links)
            {
                report["mode"] = "rewrite_links";
                report["modeRule"] = "the link pass alone: no folder is renamed, no repo re-rooted, no other stored path rewritten, no rename_map row written";
            }
            else
            {
                report["mode"] = "rewrite_deliverables";
                report["modeRule"] = "the deliverable pass alone: no folder is renamed, no repo re-rooted, no other stored path rewritten, no "
                                     "rename_map row written";
            }
            if (params.rewrite_links)
            {
                report["linkRewrite"] = std::move(link_rewrite);
            }
            if (params.rewrite_deliverables)
            {
                auto deliverables = deliverable_changes(db, pairs);
                if (!deliverables)
                {
                    return std::unexpected(deliverables.error());
                }
                report["deliverableRewrite"] = deliverable_section(*deliverables, pairs);
                expected += deliverables->rewrites();
                if (!deliverables->chained.empty())
                {
                    result.not_ready.push_back(chained_reason(*deliverables));
                }
            }
            report["expectedCount"] = expected;
            report["readyToConfirm"] = result.not_ready.empty();
            report["notReady"] = result.not_ready;
            // Per mode: the swapped job of a pass takes only what that pass rewrites (a deliverable conflict writes nothing).
            if (params.rewrite_links && params.rewrite_deliverables)
            {
                report["reverse"] = "put the job's database copy back, or change the rows of the audit list back one by one; the swapped job is not "
                                    "a reverse (it also takes the texts and deliverable paths written under the new prefix since the move)";
            }
            else if (params.rewrite_links)
            {
                report["reverse"] = "put the job's database copy back, or change the texts of the audit list back one by one; the swapped job is not "
                                    "a reverse (it also takes the texts written under the new prefix since the move)";
            }
            else
            {
                report["reverse"] = "put the job's database copy back, or change the paths of the audit list back one by one; the swapped job is not "
                                    "a reverse (it also takes the deliverable paths written under the new prefix since the move)";
            }
            result.dry.report_json = report.dump();
            result.dry.expected_count = expected;
            return result;
        }

        [[nodiscard]] std::expected<DryRunResult, Error> dry_run_with_gate(Database& db, const MoveRootParams& params)
        {
            if (params.pass_only())
            {
                return pass_dry_run(db, params);
            }
            const std::vector<Pair> pairs = classify_pairs(params);
            DryRunResult result;
            nlohmann::json report{{"kind", kMoveRootKind}, {"from", params.from}, {"to", params.to}};
            std::int64_t expected = 0;

            // Folders.
            nlohmann::json folders = nlohmann::json::array();
            nlohmann::json owner_steps = nlohmann::json::array();
            int kaarne_renames = 0;
            for (const auto& pair : pairs)
            {
                nlohmann::json folder{{"from", pair.from}, {"to", pair.to}, {"owner", pair.kaarne_owned ? "kaarne" : "owner"}, {"state", pair.state}};
                if (!pair.reason.empty())
                {
                    folder["why"] = pair.reason;
                }
                if (pair.kaarne_owned)
                {
                    folder["kaarneRoot"] = pair.root_name;
                    folder["action"] = pair.state == "pending" ? "the job renames it" : pair.state == "done" ? "already renamed" : "nothing to rename";
                    if (pair.state == "pending" || pair.state == "done")
                    {
                        ++kaarne_renames;
                    }
                }
                else if (pair.state == "pending")
                {
                    const std::string step = owner_step(pair);
                    folder["step"] = step;
                    owner_steps.push_back(step);
                    result.not_ready.push_back("the owner's folder \"" + pair.from + "\" is not renamed yet: " + step);
                }
                else
                {
                    folder["action"] = pair.state == "done" ? "renamed by the owner" : "nothing to rename";
                }
                if (pair.state == "collision")
                {
                    result.not_ready.push_back("both \"" + pair.from + "\" and \"" + pair.to +
                                               "\" exist: the job never merges two folders; move one of them away first");
                }
                folders.push_back(std::move(folder));
            }
            report["folders"] = std::move(folders);
            if (!params.derived_folders.empty())
            {
                report["derivedFolders"] = params.derived_folders;
            }
            report["ownerSteps"] = std::move(owner_steps);
            report["kaarneRenames"] = kaarne_renames;
            expected += kaarne_renames;

            // Repos.
            auto moves = repo_moves(db, pairs);
            if (!moves)
            {
                return std::unexpected(moves.error());
            }
            nlohmann::json repos = nlohmann::json::array();
            for (const auto& move : *moves)
            {
                const Rebased root{.path = move.rebase.new_local_root, .pair = move.pair};
                const bool exists_now = path_exists(root.path);
                const bool will = will_exist(move.rebase.old_local_root, root);
                // Where the tracked files are looked for: the new root once it is there, else the old one when
                // the folder's rename is still to come (the files move with it).
                const std::string probe_root = exists_now ? root.path : (will ? move.rebase.old_local_root : root.path);
                auto files = repo_file_paths(db, move.rebase.repo_id);
                if (!files)
                {
                    return std::unexpected(files.error());
                }
                std::int64_t found = 0;
                nlohmann::json not_found = nlohmann::json::array();
                std::int64_t not_found_count = 0;
                for (const auto& file : *files)
                {
                    const auto on_disk = kaarne::path_from_utf8(file).is_absolute() ? kaarne::path_from_utf8(file)
                                                                                    : kaarne::path_from_utf8(probe_root) / kaarne::path_from_utf8(file);
                    std::error_code ec;
                    if (std::filesystem::is_regular_file(on_disk, ec) && !ec)
                    {
                        ++found;
                    }
                    else
                    {
                        ++not_found_count;
                        if (not_found.size() < 20)
                        {
                            not_found.push_back(file);
                        }
                    }
                }
                repos.push_back(nlohmann::json{
                    {"repo", move.rebase.root_path},
                    {"oldRoot", move.rebase.old_local_root},
                    {"newRoot", root.path},
                    {"newRootExists", exists_now},
                    {"reroot", will},
                    {"filesCheckedAt", exists_now ? "new root" : (will ? "old root (the files move with the folder)" : "new root")},
                    {"tracked", files->size()},
                    {"found", found},
                    {"notFound", not_found_count},
                    {"notFoundSample", std::move(not_found)},
                });
                if (will)
                {
                    ++expected;
                    result.dry.repos.push_back(move.rebase.root_path);
                }
            }
            report["repos"] = std::move(repos);

            // Dependent rows.
            const Probe dry_probe = [](std::string_view old_path, const Rebased& rebased) { return will_exist(old_path, rebased); };
            nlohmann::json dependent = nlohmann::json::object();
            for (const auto& table : dependent_tables())
            {
                auto rows = read_candidate_rows(db, table, pairs, "", 0);
                if (!rows)
                {
                    return std::unexpected(rows.error());
                }
                for (std::size_t c = 0; c < table.columns.size(); ++c)
                {
                    std::int64_t matching = 0;
                    std::int64_t rewrite = 0;
                    for (const auto& row : *rows)
                    {
                        if (!row.values[c])
                        {
                            continue;
                        }
                        const auto plan = plan_value(table.columns[c], *row.values[c], pairs, dry_probe);
                        matching += plan.matching;
                        rewrite += plan.rewritten;
                    }
                    dependent[table.table + "." + table.columns[c].name] =
                        nlohmann::json{{"matching", matching}, {"rewrite", rewrite}, {"newPathMissing", matching - rewrite}};
                    expected += rewrite;
                }
            }
            report["dependentRows"] = std::move(dependent);
            report["dependentRowsRule"] = "a stored path is rewritten only when its new path exists; the others keep their old text";

            // Deliverable paths: the link rule, not the existence rule above.
            auto deliverables = deliverable_changes(db, pairs);
            if (!deliverables)
            {
                return std::unexpected(deliverables.error());
            }
            report["deliverableRewrite"] = deliverable_section(*deliverables, pairs);
            expected += deliverables->rewrites();
            if (!deliverables->chained.empty())
            {
                result.not_ready.push_back(chained_reason(*deliverables));
            }

            // Blockers: a running session in a folder that moves.
            nlohmann::json blockers = nlohmann::json::array();
            auto running = running_sessions_under(db, pairs, blockers);
            if (!running)
            {
                return std::unexpected(running.error());
            }
            for (const auto& id : *running)
            {
                result.not_ready.push_back("session " + id + " is running in a folder that moves: stop every session first");
            }
            report["blockers"] = std::move(blockers);

            // What move_root does not change.
            auto links = workspace_links_of(db, *moves);
            if (!links)
            {
                return std::unexpected(links.error());
            }
            report["workspaceLinks"] = std::move(*links);
            report["workspaceLinksRule"] = "not changed by move_root; a move that also renames a workspace or repo removes them in the "
                                           "rename_workspace job, whose dry run lists them";
            nlohmann::json owner_notes = nlohmann::json::array();
            for (const auto& pair : pairs)
            {
                const std::string old_name = last_component(pair.from);
                const std::string new_name = last_component(pair.to);
                if (pair.kaarne_owned || old_name == new_name)
                {
                    continue;
                }
                auto docs = doc_paths_starting_with(db, old_name);
                if (!docs)
                {
                    return std::unexpected(docs.error());
                }
                if (*docs > 0)
                {
                    owner_notes.push_back(std::to_string(*docs) + " plan docPath(s) start with \"" + old_name +
                                          "/\": they are vault-relative and follow the vault folder's name; this job does not rewrite them");
                }
            }
            report["ownerNotes"] = std::move(owner_notes);
            report["manualSteps"] = nlohmann::json::array({
                "git worktree repair, in each moved checkout (git stores a worktree's absolute path in both directions); pass the new "
                "worktree paths when the worktrees folder moved too",
                "config.json keys build_root / cache_root / worktrees_root, or the env names KAARNE_BUILD_ROOT / KAARNE_CACHE_ROOT / "
                "KAARNE_WORKTREES_ROOT, when a Kaarne root itself moved: edit them by hand",
                "kaarne setup, in the moved checkout: writes the hooks and .mcp.json again",
            });
            report["expectedCount"] = expected;
            report["readyToConfirm"] = result.not_ready.empty();
            report["notReady"] = result.not_ready;
            report["reverse"] = "the same job with from and to swapped (the owner's renames are his to reverse)";
            result.dry.report_json = report.dump();
            result.dry.expected_count = expected;
            return result;
        }

        [[nodiscard]] std::expected<MoveRootParams, Error> context_params(const JobContext& context)
        {
            return parse_move_root_params(context.params_json);
        }

        [[nodiscard]] std::size_t parse_index(const std::string& cursor)
        {
            return cursor.empty() ? 0 : static_cast<std::size_t>(std::stoull(cursor));
        }

        // ---- the phases --------------------------------------------------------------------------------------------

        // One Kaarne-owned folder per batch; the cursor is the index of the next one.
        [[nodiscard]] std::expected<std::optional<std::string>, Error> rename_kaarne_folders(Database&, const JobContext& context,
                                                                                            const std::string& cursor)
        {
            auto params = context_params(context);
            if (!params)
            {
                return std::unexpected(params.error());
            }
            std::vector<Pair> kaarne;
            for (auto& pair : classify_pairs(*params))
            {
                if (pair.kaarne_owned)
                {
                    kaarne.push_back(std::move(pair));
                }
            }
            const std::size_t index = parse_index(cursor);
            if (index >= kaarne.size())
            {
                return std::optional<std::string>{};
            }
            const Pair& pair = kaarne[index];
            if (pair.state == "collision")
            {
                return std::unexpected(move_error("both \"" + pair.from + "\" and \"" + pair.to + "\" exist; nothing was renamed"));
            }
            if (pair.state == "pending")
            {
                const auto from = kaarne::path_from_utf8(pair.from);
                const auto to = kaarne::path_from_utf8(pair.to);
                std::error_code ec;
                std::filesystem::create_directories(to.parent_path(), ec);
                ec.clear();
                std::filesystem::rename(from, to, ec);
                if (ec)
                {
                    return std::unexpected(move_error("could not rename \"" + pair.from + "\" to \"" + pair.to + "\": " + ec.message() +
                                                      " -- a process holds it or something under it (its working folder, an open file); "
                                                      "nothing more was renamed: stop that process, then resume this job"));
                }
            }
            // done / absent: nothing to do (a repeated batch finds its own rename done).
            if (index + 1 >= kaarne.size())
            {
                return std::optional<std::string>{};
            }
            return std::optional<std::string>(std::to_string(index + 1));
        }

        [[nodiscard]] std::expected<std::optional<std::string>, Error> reroot_repos(Database& db, const JobContext& context, const std::string&)
        {
            auto params = context_params(context);
            if (!params)
            {
                return std::unexpected(params.error());
            }
            const auto pairs = classify_pairs(*params);
            auto moves = repo_moves(db, pairs);
            if (!moves)
            {
                return std::unexpected(moves.error());
            }
            for (const auto& move : *moves)
            {
                if (!path_exists(move.rebase.new_local_root))
                {
                    if (path_exists(move.rebase.old_local_root))
                    {
                        return std::unexpected(move_error("repo " + move.rebase.root_path + ": the new root \"" + move.rebase.new_local_root +
                                                          "\" does not exist and \"" + move.rebase.old_local_root +
                                                          "\" is still there: rename the folder, then resume this job"));
                    }
                    continue; // neither root exists: the dry run did not count it; left as it is
                }
                auto set = rebase_repo_local_root(db, move.rebase.repo_id, move.rebase.old_local_root, move.rebase.new_local_root);
                if (!set)
                {
                    return std::unexpected(set.error());
                }
                if (!*set)
                {
                    return std::unexpected(move_error("repo " + move.rebase.root_path + ": local_root changed while the job ran"));
                }
            }
            return std::optional<std::string>{};
        }

        [[nodiscard]] JobPhase rewrite_phase(const Table& table)
        {
            return JobPhase{
                .name = "rewrite_" + table.table,
                .writes = true,
                .run_batch = [table](Database& db, const JobContext& context, const std::string& cursor) -> std::expected<std::optional<std::string>, Error> {
                    auto params = context_params(context);
                    if (!params)
                    {
                        return std::unexpected(params.error());
                    }
                    const auto pairs = classify_pairs(*params);
                    auto rows = read_candidate_rows(db, table, pairs, cursor, kMoveRootBatchRows);
                    if (!rows)
                    {
                        return std::unexpected(rows.error());
                    }
                    const Probe apply_probe = [](std::string_view, const Rebased& rebased) { return path_exists(rebased.path); };
                    for (const auto& row : *rows)
                    {
                        for (std::size_t c = 0; c < table.columns.size(); ++c)
                        {
                            if (!row.values[c])
                            {
                                continue;
                            }
                            const auto plan = plan_value(table.columns[c], *row.values[c], pairs, apply_probe);
                            if (!plan.new_value)
                            {
                                continue;
                            }
                            auto update = Statement::create(db, "UPDATE " + table.table + " SET " + table.columns[c].name + " = ?1 WHERE " +
                                                                    table.key + " = ?2 AND " + table.columns[c].name + " = ?3");
                            if (!update)
                            {
                                return std::unexpected(update.error());
                            }
                            if (auto r = update->bind(1, std::string_view(*plan.new_value)); !r)
                            {
                                return std::unexpected(r.error());
                            }
                            if (auto r = update->bind(2, std::string_view(row.key)); !r)
                            {
                                return std::unexpected(r.error());
                            }
                            if (auto r = update->bind(3, std::string_view(*row.values[c])); !r)
                            {
                                return std::unexpected(r.error());
                            }
                            if (auto r = update->step(); !r)
                            {
                                return std::unexpected(r.error());
                            }
                        }
                    }
                    if (static_cast<int>(rows->size()) < kMoveRootBatchRows)
                    {
                        return std::optional<std::string>{};
                    }
                    return std::optional<std::string>(rows->back().key);
                },
            };
        }

        [[nodiscard]] std::expected<std::optional<std::string>, Error> record_rename(Database& db, const JobContext& context, const std::string&)
        {
            auto params = context_params(context);
            if (!params)
            {
                return std::unexpected(params.error());
            }
            const std::string now = utc_now();
            for (const auto& pair : classify_pairs(*params))
            {
                if (pair.state != "done")
                {
                    continue; // nothing moved for this pair (absent): no row
                }
                auto added = add_rename(db, RenameMapEntry{
                                                .kind = "local_root_prefix", .old_value = pair.from, .new_value = pair.to, .job_id = context.job_id, .created_at = now});
                if (!added)
                {
                    return std::unexpected(added.error());
                }
            }
            return std::optional<std::string>{};
        }

        // The old prefixes of every PREPARED rename_path job, by repo. Its files are held, not moved yet: the user's
        // rename is on disk, the rows move at the job's APPLY, so until then they read missing without being lost.
        using HeldPrefixes = std::map<std::string, std::vector<std::string>>;

        [[nodiscard]] std::expected<HeldPrefixes, Error> prepared_rename_path_prefixes(Database& db)
        {
            auto jobs = list_jobs(db, JobListFilter{.statuses = {"prepared"}, .kind = std::string(kRenamePathKind), .source = "runner", .limit = 500});
            if (!jobs)
            {
                return std::unexpected(jobs.error());
            }
            HeldPrefixes out;
            for (const auto& job : *jobs)
            {
                auto params = parse_rename_path_params(job.params_json);
                if (params) // an unreadable row holds nothing we can name
                {
                    out[params->repo].push_back(params->from);
                }
            }
            return out;
        }

        [[nodiscard]] bool is_held_by_prepared_rename(const HeldPrefixes& held, const std::string& repo, std::string path)
        {
            const auto found = held.find(repo);
            if (found == held.end())
            {
                return false;
            }
            std::replace(path.begin(), path.end(), '\\', '/');
            return std::ranges::any_of(found->second, [&path](const std::string& prefix) {
                return path == prefix || (path.size() > prefix.size() && path.starts_with(prefix) && path[prefix.size()] == '/');
            });
        }

        // The link pass: every link text under a pair, in one batch (tens to hundreds of rows). Only when the params
        // ask for it (rewriteLinks).
        [[nodiscard]] std::expected<std::optional<std::string>, Error> rewrite_links(Database& db, const JobContext& context, const std::string&)
        {
            auto params = context_params(context);
            if (!params)
            {
                return std::unexpected(params.error());
            }
            if (!params->rewrite_links)
            {
                return std::optional<std::string>{};
            }
            const auto pairs = classify_pairs(*params);
            auto changes = link_changes(db, pairs);
            if (!changes)
            {
                return std::unexpected(changes.error());
            }
            nlohmann::json audit = nlohmann::json::array();
            std::int64_t merged = 0;
            for (const auto& change : *changes)
            {
                if (auto applied = apply_link_change(db, change); !applied)
                {
                    return std::unexpected(applied.error());
                }
                merged += change.merge ? 1 : 0;
                audit.push_back(link_change_json(change));
            }
            auto set = set_job_report_section(db, context.job_id, "links",
                                              nlohmann::json{{"rewritten", static_cast<std::int64_t>(changes->size()) - merged},
                                                             {"merged", merged},
                                                             {"audit", std::move(audit)},
                                                             {"rule", kLinkRule}}
                                                  .dump());
            if (!set)
            {
                return std::unexpected(set.error());
            }
            if (!*set)
            {
                return std::unexpected(move_error("job " + context.job_id + " is not running: the audit list is not written, no link was changed"));
            }
            return std::optional<std::string>{};
        }

        // The deliverable pass: every listed deliverable path under a pair, in one batch (a task lists at
        // most 200). In the whole move and when the params ask for it (rewriteDeliverables); not in the link pass alone.
        // A conflict is not written; the report lists every one ("deliverables".conflicts), and verify holds the job to it.
        [[nodiscard]] std::expected<std::optional<std::string>, Error> rewrite_deliverables(Database& db, const JobContext& context,
                                                                                            const std::string&)
        {
            auto params = context_params(context);
            if (!params)
            {
                return std::unexpected(params.error());
            }
            if (params->pass_only() && !params->rewrite_deliverables)
            {
                return std::optional<std::string>{};
            }
            const auto pairs = classify_pairs(*params);
            auto plan = deliverable_changes(db, pairs);
            if (!plan)
            {
                return std::unexpected(plan.error());
            }
            if (!plan->chained.empty())
            {
                return std::unexpected(move_error(chained_reason(*plan) + "; no deliverable path was changed"));
            }
            nlohmann::json audit = nlohmann::json::array();
            nlohmann::json conflicts = nlohmann::json::array();
            for (const auto& change : plan->changes)
            {
                if (change.conflict())
                {
                    conflicts.push_back(deliverable_change_json(change));
                    continue;
                }
                auto moved = move_task_deliverable_path(db, change.task_id, change.old_path, change.new_path);
                if (!moved)
                {
                    return std::unexpected(moved.error());
                }
                if (!*moved)
                {
                    return std::unexpected(move_error("task " + change.task_id + ", deliverable \"" + change.old_path +
                                                      "\" changed while the job ran; the batch is rolled back -- stop the daemon and run the same "
                                                      "command again"));
                }
                audit.push_back(deliverable_change_json(change));
            }
            auto set = set_job_report_section(db, context.job_id, "deliverables",
                                              nlohmann::json{{"rewritten", plan->rewrites()},
                                                             {"conflict", plan->conflicts()},
                                                             {"audit", std::move(audit)},
                                                             {"conflicts", std::move(conflicts)},
                                                             {"rule", kDeliverableRule}}
                                                  .dump());
            if (!set)
            {
                return std::unexpected(set.error());
            }
            if (!*set)
            {
                return std::unexpected(move_error("job " + context.job_id + " is not running: the audit list is not written, no deliverable was changed"));
            }
            return std::optional<std::string>{};
        }

        // What is left under a `from` after the pass: exactly the conflicts the job reported, nothing else.
        [[nodiscard]] std::expected<std::optional<std::string>, Error> verify_deliverables(Database& db, const JobContext& context,
                                                                                           const MoveRootParams& params)
        {
            const auto pairs = classify_pairs(params);
            auto left = deliverable_changes(db, pairs);
            if (!left)
            {
                return std::unexpected(left.error());
            }
            auto job = get_job(db, context.job_id);
            if (!job)
            {
                return std::unexpected(job.error());
            }
            std::set<std::string> reported;
            if (*job)
            {
                const auto report = nlohmann::json::parse((*job)->report_json, nullptr, false);
                if (report.is_object() && report.contains("deliverables") && report["deliverables"].contains("conflicts"))
                {
                    for (const auto& entry : report["deliverables"]["conflicts"])
                    {
                        reported.insert(conflict_key(entry.value("task", std::string{}), entry.value("from", std::string{})));
                    }
                }
            }
            std::size_t unreported = left->chained.size();
            std::string first = left->chained.empty() ? std::string{} : left->chained.front();
            std::set<std::string> found;
            for (const auto& change : left->changes)
            {
                const std::string key = conflict_key(change.task_id, change.old_path);
                if (change.conflict() && reported.contains(key))
                {
                    found.insert(key);
                    continue;
                }
                if (unreported++ == 0 && first.empty())
                {
                    first = "task " + change.task_id + ": " + change.old_path;
                }
            }
            if (unreported > 0)
            {
                return std::unexpected(move_error("verify: " + std::to_string(unreported) +
                                                  " listed deliverable path(s) under an old prefix that the job did not report (first: " + first +
                                                  ") were declared while the job ran: stop the daemon and run the same command again"));
            }
            if (found.size() != reported.size())
            {
                return std::unexpected(move_error("verify: " + std::to_string(reported.size() - found.size()) +
                                                  " reported deliverable conflict(s) changed while the job ran: stop the daemon and run the same "
                                                  "command again"));
            }
            return std::optional<std::string>{};
        }

        [[nodiscard]] std::expected<std::optional<std::string>, Error> verify_links(Database& db, const MoveRootParams& params)
        {
            const auto pairs = classify_pairs(params);
            auto left = link_changes(db, pairs);
            if (!left)
            {
                return std::unexpected(left.error());
            }
            if (!left->empty())
            {
                return std::unexpected(move_error("verify: " + std::to_string(left->size()) + " link text(s) under an old prefix (first: " +
                                                  left->front().old_target + ", " + link_owner(left->front()) +
                                                  ") were written while the job ran: stop the daemon and run the same command again"));
            }
            return std::optional<std::string>{};
        }

        // A phase of the move itself: skipped by the link pass, which writes link rows only.
        [[nodiscard]] JobPhase move_phase(JobPhase phase)
        {
            phase.run_batch = [run = std::move(phase.run_batch)](Database& db, const JobContext& context,
                                                                 const std::string& cursor) -> std::expected<std::optional<std::string>, Error> {
                auto params = context_params(context);
                if (!params)
                {
                    return std::unexpected(params.error());
                }
                if (params->pass_only())
                {
                    return std::optional<std::string>{};
                }
                return run(db, context, cursor);
            };
            return phase;
        }

        [[nodiscard]] std::expected<std::optional<std::string>, Error> verify(Database& db, const JobContext& context, const std::string&)
        {
            auto params = context_params(context);
            if (!params)
            {
                return std::unexpected(params.error());
            }
            if (params->pass_only())
            {
                if (params->rewrite_links)
                {
                    if (auto checked = verify_links(db, *params); !checked)
                    {
                        return checked;
                    }
                }
                if (params->rewrite_deliverables)
                {
                    return verify_deliverables(db, context, *params);
                }
                return std::optional<std::string>{};
            }
            if (auto checked = verify_deliverables(db, context, *params); !checked)
            {
                return checked;
            }
            auto held_prefixes = prepared_rename_path_prefixes(db);
            if (!held_prefixes)
            {
                return std::unexpected(held_prefixes.error());
            }
            std::string missing_text;
            std::size_t missing_total = 0;
            std::size_t held_total = 0;
            std::set<std::string> seen;
            for (const auto& pair : classify_pairs(*params))
            {
                auto under = list_local_root_rebases(db, pair.to, pair.to);
                if (!under)
                {
                    return std::unexpected(under.error());
                }
                for (const auto& repo : *under)
                {
                    if (!seen.insert(repo.root_path).second)
                    {
                        continue;
                    }
                    auto stale = stale_paths(db, repo.root_path, "");
                    if (!stale)
                    {
                        return std::unexpected(stale.error());
                    }
                    for (const auto& report : *stale)
                    {
                        std::size_t missing_here = 0;
                        for (const auto& path : report.missing)
                        {
                            if (is_held_by_prepared_rename(*held_prefixes, report.repo, path))
                            {
                                ++held_total; // held by a prepared rename_path: its APPLY moves the row, so it is not missing
                                continue;
                            }
                            if (++missing_here <= 5)
                            {
                                missing_text += (missing_text.empty() ? "" : ", ") + report.repo + ":" + path;
                            }
                        }
                        missing_total += missing_here;
                    }
                }
            }
            if (held_total > 0)
            {
                auto set = set_job_report_section(
                    db, context.job_id, "held",
                    nlohmann::json{{"paths", held_total},
                                   {"rule", "tracked paths under the old prefix of a prepared rename_path job: not counted as missing here, "
                                            "the job's APPLY moves their rows once the folder is renamed"}}
                        .dump());
                if (!set)
                {
                    return std::unexpected(set.error());
                }
            }
            if (missing_total > 0)
            {
                return std::unexpected(move_error("verify: " + std::to_string(missing_total) + " tracked file(s) read missing after the move (" +
                                                  missing_text + "); the stored paths stand rewritten -- find the files, then resume, or reverse "
                                                                 "the job with the paths swapped"));
            }
            return std::optional<std::string>{};
        }
    } // namespace

    std::string move_root_params_json(const MoveRootParams& params)
    {
        nlohmann::json roots = nlohmann::json::array();
        for (const auto& root : params.kaarne_roots)
        {
            roots.push_back(nlohmann::json{{"name", root.name}, {"path", root.path}});
        }
        nlohmann::json folders = nlohmann::json::array();
        for (const auto& folder : params.folders)
        {
            nlohmann::json entry{{"from", folder.from}, {"to", folder.to}};
            if (!folder.reason.empty())
            {
                entry["reason"] = folder.reason;
            }
            folders.push_back(std::move(entry));
        }
        nlohmann::json json{{"from", params.from}, {"to", params.to}, {"kaarneRoots", roots}, {"folders", folders}};
        if (!params.derived_folders.empty())
        {
            json["derivedFolders"] = params.derived_folders;
        }
        if (params.rewrite_links)
        {
            json["rewriteLinks"] = true;
        }
        if (params.rewrite_deliverables)
        {
            json["rewriteDeliverables"] = true;
        }
        return json.dump();
    }

    std::expected<MoveRootParams, Error> parse_move_root_params(std::string_view params_json)
    {
        const auto json = nlohmann::json::parse(params_json, nullptr, false);
        if (json.is_discarded() || !json.is_object())
        {
            return std::unexpected(move_error("params are not a JSON object"));
        }
        const auto text = [](const nlohmann::json& object, const char* key) {
            return object.contains(key) && object[key].is_string() ? object[key].get<std::string>() : std::string{};
        };
        MoveRootParams params{.from = text(json, "from"), .to = text(json, "to"), .derived_folders = text(json, "derivedFolders")};
        // "kaarneRoots" is the one roots key, written and read: params without
        // it as an array are refused below, after the checks that come first. A roots key in
        // another spelling is an unknown key, never read (it would turn every pair owner-owned).
        constexpr const char* kRootsKey = "kaarneRoots";
        const bool has_roots = json.contains(kRootsKey) && json[kRootsKey].is_array();
        if (has_roots)
        {
            for (const auto& root : json[kRootsKey])
            {
                if (root.is_object() && !text(root, "path").empty())
                {
                    params.kaarne_roots.push_back(MoveRootRoot{.name = text(root, "name"), .path = text(root, "path")});
                }
            }
        }
        if (json.contains("folders") && json["folders"].is_array())
        {
            for (const auto& folder : json["folders"])
            {
                if (!folder.is_object())
                {
                    return std::unexpected(move_error("every folders entry is an object {from, to}"));
                }
                params.folders.push_back(MoveRootPair{.from = text(folder, "from"), .to = text(folder, "to"), .reason = text(folder, "reason")});
            }
        }
        if (json.contains("rewriteLinks") && !json["rewriteLinks"].is_null())
        {
            if (!json["rewriteLinks"].is_boolean())
            {
                return std::unexpected(move_error("rewriteLinks must be true or false"));
            }
            params.rewrite_links = json["rewriteLinks"].get<bool>();
        }
        if (json.contains("rewriteDeliverables") && !json["rewriteDeliverables"].is_null())
        {
            if (!json["rewriteDeliverables"].is_boolean())
            {
                return std::unexpected(move_error("rewriteDeliverables must be true or false"));
            }
            params.rewrite_deliverables = json["rewriteDeliverables"].get<bool>();
        }
        std::vector<MoveRootPair> pairs{{params.from, params.to}};
        pairs.insert(pairs.end(), params.folders.begin(), params.folders.end());
        for (const auto& pair : pairs)
        {
            if (!is_absolute_path(pair.from) || !is_absolute_path(pair.to))
            {
                return std::unexpected(move_error("from and to must both be absolute paths (got \"" + pair.from + "\" -> \"" + pair.to + "\")"));
            }
            if (rebase_path_prefix(pair.to, pair.from, pair.from) || rebase_path_prefix(pair.from, pair.to, pair.to))
            {
                return std::unexpected(move_error("\"" + pair.from + "\" -> \"" + pair.to +
                                                  "\": one lies inside the other (or they are the same folder); a move needs two separate places"));
            }
        }
        for (std::size_t i = 0; i < pairs.size(); ++i)
        {
            for (std::size_t j = 0; j < pairs.size(); ++j)
            {
                if (i != j && rebase_path_prefix(pairs[i].from, pairs[j].from, pairs[j].from))
                {
                    return std::unexpected(move_error("\"" + pairs[i].from + "\" lies inside \"" + pairs[j].from +
                                                      "\", which moves too: give the outer folder only"));
                }
                // A pass (links, deliverables): a text moved by one pair must not lie under another pair, or a second run
                // moves it again.
                if (params.pass_only() && i != j &&
                    (rebase_path_prefix(pairs[i].to, pairs[j].from, pairs[j].from) || rebase_path_prefix(pairs[j].from, pairs[i].to, pairs[i].to)))
                {
                    return std::unexpected(move_error("\"" + pairs[i].to + "\" (a new folder) and \"" + pairs[j].from +
                                                      "\" (an old one) overlap: the pass would move a path twice; run the moves one by one"));
                }
            }
        }
        if (!has_roots)
        {
            return std::unexpected(move_error("params have no \"" + std::string(kRootsKey) +
                                              "\" array (the Kaarne roots this move renames under; [] when there are none)"));
        }
        return params;
    }

    MoveRootParams reversed_move_root_params(const MoveRootParams& params)
    {
        MoveRootParams reversed{.from = params.to,
                                .to = params.from,
                                .kaarne_roots = params.kaarne_roots,
                                .rewrite_links = params.rewrite_links,
                                .rewrite_deliverables = params.rewrite_deliverables};
        std::vector<MoveRootPair> pairs{{params.from, params.to}};
        for (const auto& folder : params.folders)
        {
            reversed.folders.push_back(MoveRootPair{.from = folder.to, .to = folder.from});
            pairs.push_back(folder);
        }
        // A Kaarne root the forward job renamed is still Kaarne's under its new name.
        for (const auto& root : params.kaarne_roots)
        {
            for (const auto& pair : pairs)
            {
                if (auto renamed = rebase_path_prefix(root.path, pair.from, pair.to))
                {
                    reversed.kaarne_roots.push_back(MoveRootRoot{.name = root.name, .path = *renamed});
                }
            }
        }
        return reversed;
    }

    std::expected<JobDryRun, Error> move_root_dry_run(Database& db, const MoveRootParams& params)
    {
        auto result = dry_run_with_gate(db, params);
        if (!result)
        {
            return std::unexpected(result.error());
        }
        return std::move(result->dry);
    }

    JobKind move_root_job_kind()
    {
        JobKind kind;
        kind.kind = std::string(kMoveRootKind);
        // The first dry run (the row reads dry_run) always stores its report, so the user sees the steps and
        // the job waits at awaiting_confirmation. The dry run a confirm runs again (the row reads
        // awaiting_confirmation) refuses while a folder the user renames is not renamed, two folders collide or a session
        // runs in a moving folder -- the confirm is refused with the reason and the row stays where it is.
        kind.dry_run = [](Database& db, const JobContext& context) -> std::expected<JobDryRun, Error> {
            auto params = context_params(context);
            if (!params)
            {
                return std::unexpected(params.error());
            }
            auto result = dry_run_with_gate(db, *params);
            if (!result)
            {
                return std::unexpected(result.error());
            }
            if (!result->not_ready.empty())
            {
                auto row = get_job(db, context.job_id);
                if (!row)
                {
                    return std::unexpected(row.error());
                }
                if (*row && (*row)->status == "awaiting_confirmation")
                {
                    std::string reasons;
                    for (const auto& reason : result->not_ready)
                    {
                        reasons += (reasons.empty() ? "" : "; ") + reason;
                    }
                    return std::unexpected(move_error("not ready to confirm: " + reasons));
                }
            }
            return std::move(result->dry);
        };
        kind.phases.push_back(move_phase(JobPhase{.name = "rename_kaarne_folders", .writes = true, .run_batch = rename_kaarne_folders}));
        kind.phases.push_back(move_phase(JobPhase{.name = "reroot_repos", .writes = true, .run_batch = reroot_repos}));
        for (const auto& table : dependent_tables())
        {
            kind.phases.push_back(move_phase(rewrite_phase(table)));
        }
        kind.phases.push_back(JobPhase{.name = "rewrite_deliverables", .writes = true, .run_batch = rewrite_deliverables});
        kind.phases.push_back(move_phase(JobPhase{.name = "record_rename", .writes = true, .run_batch = record_rename}));
        kind.phases.push_back(JobPhase{.name = "rewrite_links", .writes = true, .run_batch = rewrite_links});
        kind.phases.push_back(JobPhase{.name = "verify", .writes = false, .run_batch = verify});
        return kind;
    }
} // namespace kaarne::Storage
