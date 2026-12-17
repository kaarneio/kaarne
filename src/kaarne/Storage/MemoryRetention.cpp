// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Storage/MemoryRetention.hpp"

#include "kaarne/Storage/SearchIndex.hpp"
#include "kaarne/Storage/Statement.hpp"
#include "kaarne/Vector/Store.hpp"

#include <algorithm>
#include <chrono>
#include <deque>
#include <format>
#include <unordered_map>
#include <unordered_set>

// See MemoryRetention.hpp for the rule and the purge.
namespace kaarne::Storage
{
    namespace
    {
        [[nodiscard]] std::string format_stamp(std::chrono::sys_seconds tp)
        {
            return std::format("{:%Y-%m-%d %H:%M:%S}", tp);
        }

        [[nodiscard]] bool parse_digits(std::string_view text, std::size_t pos, std::size_t count, int& out)
        {
            int value = 0;
            for (std::size_t i = pos; i < pos + count; ++i)
            {
                if (i >= text.size() || text[i] < '0' || text[i] > '9')
                {
                    return false;
                }
                value = value * 10 + (text[i] - '0');
            }
            out = value;
            return true;
        }

        // "YYYY-MM-DD HH:MM:SS" -> sys_seconds; nullopt on anything else.
        [[nodiscard]] std::optional<std::chrono::sys_seconds> parse_stamp(std::string_view text)
        {
            if (text.size() != 19 || text[4] != '-' || text[7] != '-' || text[10] != ' ' || text[13] != ':' || text[16] != ':')
            {
                return std::nullopt;
            }
            int y = 0, mo = 0, d = 0, h = 0, mi = 0, s = 0;
            if (!parse_digits(text, 0, 4, y) || !parse_digits(text, 5, 2, mo) || !parse_digits(text, 8, 2, d) ||
                !parse_digits(text, 11, 2, h) || !parse_digits(text, 14, 2, mi) || !parse_digits(text, 17, 2, s))
            {
                return std::nullopt;
            }
            const std::chrono::year_month_day ymd{
                std::chrono::year{y}, std::chrono::month{static_cast<unsigned>(mo)}, std::chrono::day{static_cast<unsigned>(d)}};
            if (!ymd.ok() || h > 23 || mi > 59 || s > 59)
            {
                return std::nullopt;
            }
            return std::chrono::sys_days{ymd} + std::chrono::hours{h} + std::chrono::minutes{mi} + std::chrono::seconds{s};
        }

        [[nodiscard]] std::expected<void, Error> exec_bound(Database& db, std::string_view sql, std::string_view a)
        {
            auto stmt = Statement::create(db, sql);
            if (!stmt)
            {
                return std::unexpected(stmt.error());
            }
            if (auto r = stmt->bind(1, a); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = stmt->step(); !r)
            {
                return std::unexpected(r.error());
            }
            return {};
        }

        struct Row
        {
            SupersededPruneCandidate candidate;
            bool eligible = false;
        };

        // One superseded memory's purge, inside the caller's transaction.
        [[nodiscard]] std::expected<void, Error> purge_one(Database& db, std::string_view memory_id, std::string_view now)
        {
            auto tomb = Statement::create(
                db,
                "INSERT INTO memory_tombstone (memory_id, kind, title, superseded_by, visibility, author_id, workspace_id, repo_id, "
                "created_at, pruned_at) "
                "SELECT memory_id, kind, title, superseded_by, visibility, author_id, workspace_id, repo_id, created_at, ? "
                "FROM memory WHERE memory_id = ? "
                "ON CONFLICT(memory_id) DO UPDATE SET kind = excluded.kind, title = excluded.title, "
                "superseded_by = excluded.superseded_by, visibility = excluded.visibility, author_id = excluded.author_id, "
                "workspace_id = excluded.workspace_id, repo_id = excluded.repo_id, created_at = excluded.created_at, "
                "pruned_at = excluded.pruned_at");
            if (!tomb)
            {
                return std::unexpected(tomb.error());
            }
            if (auto r = tomb->bind(1, now); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = tomb->bind(2, memory_id); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = tomb->step(); !r)
            {
                return std::unexpected(r.error());
            }

            if (auto r = exec_bound(db, "DELETE FROM memory_link WHERE memory_id = ?", memory_id); !r)
            {
                return r;
            }
            if (auto r = search_index(db).delete_memory(db, memory_id); !r)
            {
                return r;
            }
            if (auto removed = Vector::default_store().remove_owner(db, "memory", memory_id); !removed)
            {
                return std::unexpected(removed.error());
            }
            if (auto r = exec_bound(db, "DELETE FROM memory_served WHERE memory_id = ?", memory_id); !r)
            {
                return r;
            }
            if (auto r = exec_bound(db, "DELETE FROM memory_retention WHERE memory_id = ?", memory_id); !r)
            {
                return r;
            }
            return exec_bound(db, "DELETE FROM memory WHERE memory_id = ?", memory_id);
        }
    } // namespace

    std::string retention_utc_now()
    {
        return format_stamp(std::chrono::floor<std::chrono::seconds>(std::chrono::system_clock::now()));
    }

    std::expected<std::string, Error> retention_cutoff(std::string_view stamp, int days)
    {
        const auto tp = parse_stamp(stamp);
        if (!tp)
        {
            return std::unexpected(Error{.code = 0, .message = "retention: not a \"YYYY-MM-DD HH:MM:SS\" timestamp: \"" + std::string(stamp) + "\""});
        }
        return format_stamp(*tp - std::chrono::days{days});
    }

    std::expected<SupersededPruneReport, Error> prune_superseded_memories(Database& db, const SupersededPruneOptions& options)
    {
        if (options.retention_days < 0)
        {
            return std::unexpected(Error{
                .code = 0, .message = "memory retention: retention_days must be >= 0 (0 = keep forever), got " + std::to_string(options.retention_days)});
        }

        SupersededPruneReport report;
        report.retention_days = options.retention_days;
        report.dry_run = options.dry_run;
        report.now = options.now.empty() ? retention_utc_now() : options.now;
        if (options.retention_days == 0)
        {
            report.disabled = true;
            return report;
        }
        auto cutoff = retention_cutoff(report.now, options.retention_days);
        if (!cutoff)
        {
            return std::unexpected(cutoff.error());
        }
        report.cutoff = *cutoff;

        // A real pass reads inside its own write transaction, so what it
        // decides on is what it deletes.
        std::optional<Transaction> transaction;
        if (!options.dry_run)
        {
            auto begun = Transaction::begin(db);
            if (!begun)
            {
                return std::unexpected(begun.error());
            }
            transaction.emplace(std::move(*begun));
        }

        // Every superseded memory with its clock and its last surfacing. Any
        // memory that points at another through superseded_by is itself
        // superseded, so this set also holds every rule-5 referer.
        auto select = Statement::create(
            db,
            "SELECT m.memory_id, m.kind, m.title, m.superseded_by, COALESCE(m.created_at, ''), "
            "COALESCE(r.superseded_at, ''), COALESCE(r.last_got_at, ''), COALESCE(s.last_served, '') "
            "FROM memory m "
            "LEFT JOIN memory_retention r ON r.memory_id = m.memory_id "
            "LEFT JOIN (SELECT memory_id, MAX(served_at) AS last_served FROM memory_served "
            "           WHERE memory_id IN (SELECT memory_id FROM memory WHERE superseded_by IS NOT NULL) "
            "           GROUP BY memory_id) s ON s.memory_id = m.memory_id "
            "WHERE m.superseded_by IS NOT NULL "
            "ORDER BY COALESCE(m.created_at, ''), m.memory_id");
        if (!select)
        {
            return std::unexpected(select.error());
        }
        std::vector<Row> rows;
        std::vector<std::string> unstamped_ids;
        while (true)
        {
            auto step = select->step();
            if (!step)
            {
                return std::unexpected(step.error());
            }
            if (!*step)
            {
                break;
            }
            Row row;
            row.candidate.memory_id = select->column_text(0);
            row.candidate.kind = select->column_text(1);
            row.candidate.title = select->column_text(2);
            row.candidate.superseded_by = select->column_text(3);
            row.candidate.created_at = select->column_text(4);
            row.candidate.superseded_at = select->column_text(5);
            const std::string last_got = select->column_text(6);
            const std::string last_served = select->column_text(7);
            row.candidate.last_surfaced_at = std::max(last_got, last_served);
            rows.push_back(std::move(row));
        }
        report.superseded_total = rows.size();

        const std::string& c = report.cutoff;
        for (auto& row : rows)
        {
            const auto& m = row.candidate;
            if (m.superseded_at.empty())
            {
                ++report.unstamped; // rule 3: no clock yet -- a real pass starts it below
                unstamped_ids.push_back(m.memory_id);
                continue;
            }
            if (m.created_at > c || m.superseded_at > c)
            {
                ++report.kept_young; // rules 2/3
                continue;
            }
            if (!m.last_surfaced_at.empty() && m.last_surfaced_at > c)
            {
                ++report.kept_surfaced; // rule 4
                continue;
            }
            row.eligible = true;
        }

        std::unordered_map<std::string, std::size_t> index_of;
        for (std::size_t i = 0; i < rows.size(); ++i)
        {
            index_of.emplace(rows[i].candidate.memory_id, i);
        }

        // Rule 5 to a fixpoint over `in` (a membership predicate): a member
        // pointed at by a non-member referer leaves. Returns how many left.
        const auto evict_referenced = [&](std::vector<char>& in) -> std::size_t {
            std::size_t evicted = 0;
            bool changed = true;
            while (changed)
            {
                changed = false;
                for (std::size_t j = 0; j < rows.size(); ++j)
                {
                    if (in[j])
                    {
                        continue;
                    }
                    const auto target = index_of.find(rows[j].candidate.superseded_by);
                    if (target != index_of.end() && in[target->second])
                    {
                        in[target->second] = 0;
                        ++evicted;
                        changed = true;
                    }
                }
            }
            return evicted;
        };

        std::vector<char> eligible(rows.size(), 0);
        for (std::size_t i = 0; i < rows.size(); ++i)
        {
            eligible[i] = rows[i].eligible ? 1 : 0;
        }
        report.kept_referenced += evict_referenced(eligible);

        // The batch cut (oldest first), then rule 5 again against the
        // eligible-but-deferred ones that stay this pass.
        std::vector<char> batch(rows.size(), 0);
        std::size_t taken = 0;
        for (std::size_t i = 0; i < rows.size(); ++i)
        {
            if (!eligible[i])
            {
                continue;
            }
            if (taken < options.batch_limit)
            {
                batch[i] = 1;
                ++taken;
            }
            else
            {
                ++report.deferred;
            }
        }
        report.deferred += evict_referenced(batch);

        // Referers first (Kahn): indegree = batch members pointing at a member.
        std::vector<std::size_t> indegree(rows.size(), 0);
        for (std::size_t j = 0; j < rows.size(); ++j)
        {
            if (!batch[j])
            {
                continue;
            }
            const auto target = index_of.find(rows[j].candidate.superseded_by);
            if (target != index_of.end() && batch[target->second])
            {
                ++indegree[target->second];
            }
        }
        std::deque<std::size_t> ready;
        for (std::size_t i = 0; i < rows.size(); ++i)
        {
            if (batch[i] && indegree[i] == 0)
            {
                ready.push_back(i);
            }
        }
        std::vector<std::size_t> order;
        while (!ready.empty())
        {
            const std::size_t j = ready.front();
            ready.pop_front();
            order.push_back(j);
            const auto target = index_of.find(rows[j].candidate.superseded_by);
            if (target != index_of.end() && batch[target->second] && --indegree[target->second] == 0)
            {
                ready.push_back(target->second);
            }
        }
        // Whatever is left is on a superseded_by cycle: kept (nothing that
        // stays points at the ordered ones, so dropping the cycle is safe).
        std::size_t ordered_members = 0;
        for (std::size_t i = 0; i < rows.size(); ++i)
        {
            ordered_members += batch[i] ? 1 : 0;
        }
        report.kept_referenced += ordered_members - order.size();

        for (const std::size_t i : order)
        {
            report.pruned.push_back(rows[i].candidate);
        }

        if (options.dry_run)
        {
            return report;
        }

        for (const auto& id : unstamped_ids)
        {
            auto stamp = Statement::create(
                db,
                "INSERT INTO memory_retention (memory_id, superseded_at) VALUES (?, ?) "
                "ON CONFLICT(memory_id) DO UPDATE SET superseded_at = excluded.superseded_at "
                "WHERE memory_retention.superseded_at IS NULL");
            if (!stamp)
            {
                return std::unexpected(stamp.error());
            }
            if (auto r = stamp->bind(1, id); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = stamp->bind(2, report.now); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = stamp->step(); !r)
            {
                return std::unexpected(r.error());
            }
            ++report.stamped;
        }

        for (const auto& candidate : report.pruned)
        {
            if (auto r = purge_one(db, candidate.memory_id, report.now); !r)
            {
                return std::unexpected(r.error());
            }
        }

        if (options.before_commit)
        {
            options.before_commit();
        }
        if (auto r = transaction->commit(); !r)
        {
            return std::unexpected(r.error());
        }
        return report;
    }

    std::string format_superseded_prune_summary(const SupersededPruneReport& report)
    {
        if (report.disabled)
        {
            return "memory-retention disabled retention_days=0 (keep forever)";
        }
        std::string line = std::format(
            "memory-retention {}={} retention_days={} cutoff=\"{}\" superseded={} stamped={} unstamped={} kept_young={} "
            "kept_surfaced={} kept_referenced={} deferred={}",
            report.dry_run ? "would-prune" : "pruned", report.pruned.size(), report.retention_days, report.cutoff,
            report.superseded_total, report.stamped, report.unstamped, report.kept_young, report.kept_surfaced,
            report.kept_referenced, report.deferred);
        if (!report.pruned.empty())
        {
            line += " ids=";
            const std::size_t shown = std::min<std::size_t>(report.pruned.size(), 20);
            for (std::size_t i = 0; i < shown; ++i)
            {
                line += (i ? "," : "") + report.pruned[i].memory_id.substr(0, 8);
            }
            if (shown < report.pruned.size())
            {
                line += ",...";
            }
        }
        return line;
    }

    std::expected<void, Error> stamp_memory_superseded(Database& db, std::string_view memory_id, std::string_view stamp)
    {
        auto stmt = Statement::create(
            db,
            "INSERT INTO memory_retention (memory_id, superseded_at) VALUES (?, ?) "
            "ON CONFLICT(memory_id) DO UPDATE SET superseded_at = excluded.superseded_at");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = stmt->bind(1, memory_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = stmt->bind(2, stamp); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = stmt->step(); !r)
        {
            return std::unexpected(r.error());
        }
        return {};
    }

    std::expected<void, Error> record_memory_access(Database& db, const std::vector<std::string>& memory_ids, std::string_view stamp)
    {
        const std::string at = stamp.empty() ? retention_utc_now() : std::string(stamp);
        auto transaction = Transaction::begin(db);
        if (!transaction)
        {
            return std::unexpected(transaction.error());
        }
        for (const auto& memory_id : memory_ids)
        {
            // Inside this write transaction, so no purge can
            // commit between this check and the stamp below.
            auto purged = Statement::create(
                db,
                "SELECT NOT EXISTS (SELECT 1 FROM memory WHERE memory_id = ?1) "
                "AND EXISTS (SELECT 1 FROM memory_tombstone WHERE memory_id = ?1)");
            if (!purged)
            {
                return std::unexpected(purged.error());
            }
            if (auto r = purged->bind(1, memory_id); !r)
            {
                return std::unexpected(r.error());
            }
            auto purged_row = purged->step();
            if (!purged_row)
            {
                return std::unexpected(purged_row.error());
            }
            if (*purged_row && purged->column_int64(0) != 0)
            {
                return std::unexpected(Error{
                    .code = 0,
                    .message = "memory " + memory_id +
                        " was purged by superseded-memory retention before this read could be recorded; read it again for its tombstone"});
            }

            auto stmt = Statement::create(
                db,
                "INSERT INTO memory_retention (memory_id, last_got_at) SELECT memory_id, ? FROM memory WHERE memory_id = ? "
                "ON CONFLICT(memory_id) DO UPDATE SET last_got_at = excluded.last_got_at");
            if (!stmt)
            {
                return std::unexpected(stmt.error());
            }
            if (auto r = stmt->bind(1, at); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = stmt->bind(2, memory_id); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = stmt->step(); !r)
            {
                return std::unexpected(r.error());
            }
        }
        return transaction->commit();
    }

    std::expected<std::optional<MemoryTombstone>, Error> find_memory_tombstone(Database& db, std::string_view memory_id)
    {
        auto stmt = Statement::create(
            db,
            "SELECT memory_id, kind, title, COALESCE(superseded_by, ''), visibility, author_id, workspace_id, repo_id, "
            "COALESCE(created_at, ''), pruned_at FROM memory_tombstone WHERE memory_id = ?");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = stmt->bind(1, memory_id); !r)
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
            return std::optional<MemoryTombstone>{};
        }
        MemoryTombstone t;
        t.memory_id = stmt->column_text(0);
        t.kind = stmt->column_text(1);
        t.title = stmt->column_text(2);
        t.superseded_by = stmt->column_text(3);
        t.visibility = stmt->column_text(4);
        if (!stmt->column_is_null(5))
        {
            t.author_id = stmt->column_int64(5);
        }
        if (!stmt->column_is_null(6))
        {
            t.workspace_id = stmt->column_int64(6);
        }
        if (!stmt->column_is_null(7))
        {
            t.repo_id = stmt->column_int64(7);
        }
        t.created_at = stmt->column_text(8);
        t.pruned_at = stmt->column_text(9);
        return std::optional<MemoryTombstone>{std::move(t)};
    }

    bool memory_tombstone_visible(const MemoryTombstone& tombstone, std::optional<std::int64_t> viewer_principal_id)
    {
        return !viewer_principal_id || tombstone.visibility == "workspace" ||
            (tombstone.author_id && *tombstone.author_id == *viewer_principal_id);
    }

    std::expected<std::vector<std::string>, Error> list_memory_tombstone_ids_with_prefix(
        Database& db, std::string_view prefix, std::optional<std::int64_t> viewer_principal_id)
    {
        // substr() rather than LIKE: the prefix is bound text, never a pattern.
        const std::string sql = std::string("SELECT memory_id FROM memory_tombstone WHERE substr(memory_id, 1, ?) = ? ") +
            (viewer_principal_id ? "AND (visibility = 'workspace' OR author_id = ?) " : "") + "ORDER BY memory_id";
        auto stmt = Statement::create(db, sql);
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = stmt->bind(1, static_cast<std::int64_t>(prefix.size())); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = stmt->bind(2, prefix); !r)
        {
            return std::unexpected(r.error());
        }
        if (viewer_principal_id)
        {
            if (auto r = stmt->bind(3, *viewer_principal_id); !r)
            {
                return std::unexpected(r.error());
            }
        }
        std::vector<std::string> ids;
        for (;;)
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
            ids.push_back(stmt->column_text(0));
        }
        return ids;
    }

    std::expected<std::optional<std::string>, Error> resolve_memory_successor(Database& db, std::string_view memory_id)
    {
        std::string current(memory_id);
        std::unordered_set<std::string> seen;
        for (int hop = 0; hop < 32; ++hop)
        {
            if (!seen.insert(current).second)
            {
                return std::optional<std::string>{}; // a loop
            }
            auto live = Statement::create(db, "SELECT COALESCE(superseded_by, '') FROM memory WHERE memory_id = ?");
            if (!live)
            {
                return std::unexpected(live.error());
            }
            if (auto r = live->bind(1, current); !r)
            {
                return std::unexpected(r.error());
            }
            auto row = live->step();
            if (!row)
            {
                return std::unexpected(row.error());
            }
            std::string next;
            if (*row)
            {
                next = live->column_text(0);
                if (next.empty())
                {
                    return std::optional<std::string>{current}; // live and current
                }
            }
            else
            {
                auto tomb = find_memory_tombstone(db, current);
                if (!tomb)
                {
                    return std::unexpected(tomb.error());
                }
                if (!*tomb || (*tomb)->superseded_by.empty())
                {
                    return std::optional<std::string>{};
                }
                next = (*tomb)->superseded_by;
            }
            current = std::move(next);
        }
        return std::optional<std::string>{};
    }

    std::expected<void, Error> forget_memory_tombstone(Database& db, std::string_view memory_id)
    {
        return exec_bound(db, "DELETE FROM memory_tombstone WHERE memory_id = ?", memory_id);
    }
} // namespace kaarne::Storage
