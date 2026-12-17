// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Storage/WakeEventStore.hpp"

#include "kaarne/Brand.hpp" // is_mcp_tool_in_history: a stored read is an orchestrator call under the active key only
#include "kaarne/Platform/Time.hpp"
#include "kaarne/Storage/AgentSessionStore.hpp"
#include "kaarne/Storage/MetaStore.hpp" // The record failure counter (kaarne_meta, no schema step)
#include "kaarne/Storage/MessageThreadStore.hpp"
#include "kaarne/Storage/OrgChartStore.hpp"
#include "kaarne/Storage/SqliteStampClock.hpp" // stamp_unix_now() -- std::time(nullptr) unless a test pins it
#include "kaarne/Storage/Statement.hpp"
#include "kaarne/Storage/WorkStore.hpp"

#include <algorithm>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cstdio>
#include <ctime>
#include <iostream>
#include <map>
#include <mutex>
#include <thread>
#include <utility>

#include <nlohmann/json.hpp>

namespace kaarne::Storage
{
    namespace
    {
        [[nodiscard]] Error refused(std::string message)
        {
            return Error{.code = kWakeEventRefusedCode, .message = std::move(message)};
        }

        // "YYYY-MM-DD HH:MM:SS" UTC, `seconds_ago` before now. Computed here and
        // bound (the BriefStore rule: the portable SQL subset, no dialect
        // tokens), so created_at / updated_at / the window cutoff / the retry
        // gate all come from one clock.
        [[nodiscard]] std::string utc_text(std::int64_t seconds_ago = 0)
        {
            std::tm tm{};
            if (!Platform::utc_tm(static_cast<std::time_t>(stamp_unix_now() - seconds_ago), tm))
            {
                return "1970-01-01 00:00:00";
            }
            char buffer[32] = {};
            const auto n = std::strftime(buffer, sizeof buffer, "%Y-%m-%d %H:%M:%S", &tm);
            return std::string(buffer, n);
        }

        constexpr std::string_view kRowColumns =
            "event_id, kind, target_session_id, target_node, subject_id, payload, created_at, updated_at, repeat_count, "
            "delivered_at, attempts, next_attempt_at, refusal_reason, refusal_detail";

        [[nodiscard]] std::optional<std::string> optional_text(const Statement& stmt, int index)
        {
            if (stmt.column_is_null(index))
            {
                return std::nullopt;
            }
            return stmt.column_text(index);
        }

        [[nodiscard]] WakeEventRow read_row(const Statement& stmt)
        {
            WakeEventRow row;
            row.event_id = stmt.column_int64(0);
            row.kind = stmt.column_text(1);
            row.target_session_id = optional_text(stmt, 2);
            row.target_node = optional_text(stmt, 3);
            row.subject_id = stmt.column_text(4);
            row.payload = stmt.column_text(5);
            row.created_at = stmt.column_text(6);
            row.updated_at = stmt.column_text(7);
            row.repeat_count = stmt.column_int64(8);
            row.delivered_at = optional_text(stmt, 9);
            row.attempts = stmt.column_int64(10);
            row.next_attempt_at = optional_text(stmt, 11);
            row.refusal_reason = optional_text(stmt, 12);
            row.refusal_detail = optional_text(stmt, 13);
            return row;
        }

        [[nodiscard]] std::expected<void, Error> bind_text(Statement& stmt, int index, const std::string& value)
        {
            return stmt.bind(index, std::string_view(value));
        }

        // Joins the caller's transaction when one is open, else opens one
        // (the BriefStore / ChannelStore idiom -- Transaction does not nest).
        [[nodiscard]] std::expected<std::optional<Transaction>, Error> own_transaction(Database& db)
        {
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
            return own;
        }

        [[nodiscard]] std::expected<std::optional<std::int64_t>, Error> find_pending(
            Database& db, std::string_view kind, std::string_view subject_id, const std::string& target_key)
        {
            auto stmt = Statement::create(
                db, "SELECT event_id FROM wake_event WHERE kind = ?1 AND subject_id = ?2 AND target_key = ?3 AND delivered_at IS NULL");
            if (!stmt)
            {
                return std::unexpected(stmt.error());
            }
            if (auto r = stmt->bind(1, kind); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = stmt->bind(2, subject_id); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = bind_text(*stmt, 3, target_key); !r)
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
            return std::optional<std::int64_t>(stmt->column_int64(0));
        }
    } // namespace

    bool is_wake_event_kind(std::string_view kind)
    {
        return std::find(kWakeEventKinds.begin(), kWakeEventKinds.end(), kind) != kWakeEventKinds.end();
    }

    WakeTarget WakeTarget::session(std::string id)
    {
        WakeTarget t;
        t.session_id = std::move(id);
        return t;
    }

    WakeTarget WakeTarget::chart_node(std::string id)
    {
        WakeTarget t;
        t.node = std::move(id);
        return t;
    }

    WakeTarget WakeTarget::chart_node(std::int64_t chart_id, std::string id)
    {
        WakeTarget t;
        t.node = std::move(id);
        t.chart_id = chart_id;
        return t;
    }

    std::string WakeTarget::key() const
    {
        if (session_id && !session_id->empty())
        {
            return "s:" + *session_id;
        }
        if (node && !node->empty())
        {
            return chart_id ? "n:" + std::to_string(*chart_id) + "/" + *node : "n:" + *node;
        }
        return {};
    }

    std::expected<WakeEventRecorded, Error> record_wake_event(
        Database& db, std::string_view kind, const WakeTarget& target, std::string_view subject_id, std::string_view payload)
    {
        if (!is_wake_event_kind(kind))
        {
            return std::unexpected(refused("wake event kind \"" + std::string(kind) +
                                           "\" is not one of report|attestation|lane|question|message|child|budget|timer|flow|poke"));
        }
        const std::string target_key = target.key();
        if (target_key.empty())
        {
            return std::unexpected(refused("a wake event needs a target: a target session id or a chart node id"));
        }
        if (subject_id.empty() || subject_id.size() > kWakeEventSubjectMaxBytes)
        {
            return std::unexpected(refused("a wake event's subject id must be 1.." + std::to_string(kWakeEventSubjectMaxBytes) + " bytes"));
        }
        if (payload.size() > kWakeEventPayloadMaxBytes)
        {
            return std::unexpected(refused("a wake event's payload is a one-liner of at most " + std::to_string(kWakeEventPayloadMaxBytes) +
                                           " bytes (ids only, never content); got " + std::to_string(payload.size())));
        }
        if (payload.find_first_of("\r\n") != std::string_view::npos)
        {
            return std::unexpected(refused("a wake event's payload is one line"));
        }

        const std::string now = utc_text();
        auto own = own_transaction(db);
        if (!own)
        {
            return std::unexpected(own.error());
        }
        auto existing = find_pending(db, kind, subject_id, target_key);
        if (!existing)
        {
            return std::unexpected(existing.error());
        }
        WakeEventRecorded recorded;
        if (*existing)
        {
            auto update = Statement::create(
                db, "UPDATE wake_event SET payload = ?2, updated_at = ?3, repeat_count = repeat_count + 1 WHERE event_id = ?1");
            if (!update)
            {
                return std::unexpected(update.error());
            }
            if (auto r = update->bind(1, **existing); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = update->bind(2, payload); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = update->bind(3, std::string_view(now)); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = update->step(); !r)
            {
                return std::unexpected(r.error());
            }
            recorded.event_id = **existing;
            recorded.created = false;
        }
        else
        {
            auto insert = Statement::create(
                db,
                "INSERT INTO wake_event (kind, target_session_id, target_node, target_key, subject_id, payload, created_at, updated_at) "
                "VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?7) RETURNING event_id");
            if (!insert)
            {
                return std::unexpected(insert.error());
            }
            if (auto r = insert->bind(1, kind); !r)
            {
                return std::unexpected(r.error());
            }
            auto bind_optional = [&](int index, const std::optional<std::string>& value) -> std::expected<void, Error> {
                if (value && !value->empty())
                {
                    return bind_text(*insert, index, *value);
                }
                return insert->bind_null(index);
            };
            if (auto r = bind_optional(2, target.session_id); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = bind_optional(3, target.node); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = bind_text(*insert, 4, target_key); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = insert->bind(5, subject_id); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = insert->bind(6, payload); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = insert->bind(7, std::string_view(now)); !r)
            {
                return std::unexpected(r.error());
            }
            auto row = insert->step();
            if (!row)
            {
                return std::unexpected(row.error());
            }
            if (!*row)
            {
                return std::unexpected(Error{.code = 0, .message = "record_wake_event: INSERT returned no id"});
            }
            recorded.event_id = insert->column_int64(0);
            recorded.created = true;
            // Drain the RETURNING statement before the commit.
            while (true)
            {
                auto more = insert->step();
                if (!more)
                {
                    return std::unexpected(more.error());
                }
                if (!*more)
                {
                    break;
                }
            }
        }
        if (*own)
        {
            if (auto r = (**own).commit(); !r)
            {
                return std::unexpected(r.error());
            }
        }
        return recorded;
    }

    std::expected<std::int64_t, Error> count_ready_wake_events(Database& db, const WakeTarget& target)
    {
        const std::string target_key = target.key();
        if (target_key.empty())
        {
            return std::int64_t{0};
        }
        auto stmt = Statement::create(
            db, "SELECT COUNT(*) FROM wake_event WHERE target_key = ?1 AND delivered_at IS NULL "
                "AND (next_attempt_at IS NULL OR next_attempt_at <= ?2)");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = bind_text(*stmt, 1, target_key); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = stmt->bind(2, std::string_view(utc_text())); !r)
        {
            return std::unexpected(r.error());
        }
        auto row = stmt->step();
        if (!row)
        {
            return std::unexpected(row.error());
        }
        return *row ? stmt->column_int64(0) : std::int64_t{0};
    }

    std::expected<std::vector<WakeEventRow>, Error> list_ready_wake_events(Database& db, const WakeTarget& target, std::size_t limit)
    {
        std::vector<WakeEventRow> rows;
        const std::string target_key = target.key();
        if (target_key.empty())
        {
            return rows;
        }
        auto stmt = Statement::create(
            db, "SELECT " + std::string(kRowColumns) +
                    " FROM wake_event WHERE target_key = ?1 AND delivered_at IS NULL "
                    "AND (next_attempt_at IS NULL OR next_attempt_at <= ?3) ORDER BY event_id LIMIT ?2");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = bind_text(*stmt, 1, target_key); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = stmt->bind(2, static_cast<std::int64_t>(limit)); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = stmt->bind(3, std::string_view(utc_text())); !r)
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
                return rows;
            }
            rows.push_back(read_row(*stmt));
        }
    }

    std::expected<std::size_t, Error> mark_wake_events_delivered(Database& db, std::span<const std::int64_t> event_ids)
    {
        if (event_ids.empty())
        {
            return std::size_t{0};
        }
        auto own = own_transaction(db);
        if (!own)
        {
            return std::unexpected(own.error());
        }
        auto stmt = Statement::create(db, "UPDATE wake_event SET delivered_at = ?2 WHERE event_id = ?1 AND delivered_at IS NULL RETURNING event_id");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        const std::string now = utc_text();
        std::size_t changed = 0;
        for (const std::int64_t id : event_ids)
        {
            if (auto r = stmt->bind(1, id); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = stmt->bind(2, std::string_view(now)); !r)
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
                ++changed;
            }
            if (auto r = stmt->reset(); !r)
            {
                return std::unexpected(r.error());
            }
        }
        if (*own)
        {
            if (auto r = (**own).commit(); !r)
            {
                return std::unexpected(r.error());
            }
        }
        return changed;
    }

    std::expected<std::vector<WakeEventGroup>, Error> coalesce_wake_events(Database& db, const WakeTarget& target, std::int64_t window_seconds)
    {
        const std::string target_key = target.key();
        if (target_key.empty())
        {
            return std::vector<WakeEventGroup>{};
        }
        // Ready rows, oldest event first. The settle cutoff is a text stamp
        // in the stored format, so "at least window_seconds old" is a plain
        // string comparison of updated_at against it.
        const std::string cutoff = utc_text(window_seconds > 0 ? window_seconds : 0);
        auto stmt = Statement::create(
            db, "SELECT " + std::string(kRowColumns) +
                    " FROM wake_event WHERE target_key = ?1 AND delivered_at IS NULL "
                    "AND (next_attempt_at IS NULL OR next_attempt_at <= ?2) ORDER BY event_id");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = bind_text(*stmt, 1, target_key); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = stmt->bind(2, std::string_view(utc_text())); !r)
        {
            return std::unexpected(r.error());
        }
        std::vector<WakeEventRow> rows;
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
            rows.push_back(read_row(*stmt));
        }
        auto groups = group_wake_event_rows(rows);
        if (window_seconds > 0)
        {
            std::erase_if(groups, [&cutoff](const WakeEventGroup& g) { return g.last_at > cutoff; });
        }
        return groups;
    }

    std::vector<WakeEventGroup> group_wake_event_rows(const std::vector<WakeEventRow>& rows)
    {
        std::vector<WakeEventGroup> groups;
        std::map<std::string, std::size_t> index; // subject -> position in `groups`
        std::vector<std::int64_t> newest_event;   // per group: event_id of the newest row
        for (const WakeEventRow& row : rows)
        {
            auto found = index.find(row.subject_id);
            if (found == index.end())
            {
                found = index.emplace(row.subject_id, groups.size()).first;
                WakeEventGroup g;
                g.subject_id = row.subject_id;
                g.first_at = row.created_at;
                g.last_at = row.updated_at;
                g.payload = row.payload;
                g.newest_kind = row.kind;
                groups.push_back(std::move(g));
                newest_event.push_back(row.event_id);
            }
            const std::size_t i = found->second;
            WakeEventGroup& g = groups[i];
            if (std::find(g.kinds.begin(), g.kinds.end(), row.kind) == g.kinds.end())
            {
                g.kinds.push_back(row.kind);
            }
            g.count += row.repeat_count;
            g.event_ids.push_back(row.event_id);
            if (row.created_at < g.first_at)
            {
                g.first_at = row.created_at;
            }
            if (row.updated_at > g.last_at || (row.updated_at == g.last_at && row.event_id >= newest_event[i]))
            {
                newest_event[i] = row.event_id;
                g.last_at = row.updated_at;
                g.payload = row.payload;
                g.newest_kind = row.kind;
            }
        }
        std::stable_sort(groups.begin(), groups.end(),
            [](const WakeEventGroup& a, const WakeEventGroup& b) { return a.event_ids.front() < b.event_ids.front(); });
        return groups;
    }

    std::expected<std::vector<WakeEventRow>, Error> list_undelivered_wake_events(Database& db, const WakeTarget& target, std::size_t limit)
    {
        std::vector<WakeEventRow> rows;
        const std::string target_key = target.key();
        if (target_key.empty())
        {
            return rows;
        }
        auto stmt = Statement::create(
            db, "SELECT " + std::string(kRowColumns) + " FROM wake_event WHERE target_key = ?1 AND delivered_at IS NULL ORDER BY event_id LIMIT ?2");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = bind_text(*stmt, 1, target_key); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = stmt->bind(2, static_cast<std::int64_t>(limit)); !r)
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
                return rows;
            }
            rows.push_back(read_row(*stmt));
        }
    }

    std::expected<std::vector<WakeEventRow>, Error> list_wake_event_log(Database& db, const WakeTarget& target, std::size_t limit)
    {
        std::vector<WakeEventRow> rows;
        const std::string target_key = target.key();
        if (target_key.empty())
        {
            return rows;
        }
        auto stmt = Statement::create(
            db, "SELECT " + std::string(kRowColumns) + " FROM wake_event WHERE target_key = ?1 ORDER BY event_id DESC LIMIT ?2");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = bind_text(*stmt, 1, target_key); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = stmt->bind(2, static_cast<std::int64_t>(limit)); !r)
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
                return rows;
            }
            rows.push_back(read_row(*stmt));
        }
    }

    namespace
    {
        // One statement run once per id, in one transaction; `bind_rest` binds
        // whatever follows ?1.
        template <typename BindRest>
        [[nodiscard]] std::expected<void, Error> for_each_event_id(
            Database& db, std::string_view sql, std::span<const std::int64_t> event_ids, const BindRest& bind_rest)
        {
            if (event_ids.empty())
            {
                return {};
            }
            auto own = own_transaction(db);
            if (!own)
            {
                return std::unexpected(own.error());
            }
            auto stmt = Statement::create(db, std::string(sql));
            if (!stmt)
            {
                return std::unexpected(stmt.error());
            }
            for (const std::int64_t id : event_ids)
            {
                if (auto r = stmt->bind(1, id); !r)
                {
                    return std::unexpected(r.error());
                }
                if (auto r = bind_rest(*stmt); !r)
                {
                    return std::unexpected(r.error());
                }
                if (auto r = stmt->step(); !r)
                {
                    return std::unexpected(r.error());
                }
                if (auto r = stmt->reset(); !r)
                {
                    return std::unexpected(r.error());
                }
            }
            if (*own)
            {
                if (auto r = (**own).commit(); !r)
                {
                    return std::unexpected(r.error());
                }
            }
            return {};
        }
    } // namespace

    std::expected<bool, Error> has_undelivered_wake_event(Database& db, const WakeTarget& target, std::string_view kind)
    {
        const std::string target_key = target.key();
        if (target_key.empty())
        {
            return false;
        }
        auto stmt = Statement::create(db, "SELECT 1 FROM wake_event WHERE target_key = ?1 AND kind = ?2 AND delivered_at IS NULL LIMIT 1");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = bind_text(*stmt, 1, target_key); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = stmt->bind(2, kind); !r)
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

    std::expected<void, Error> mark_wake_events_refused(
        Database& db, std::span<const std::int64_t> event_ids, std::string_view reason, std::string_view detail)
    {
        return for_each_event_id(
            db, "UPDATE wake_event SET refusal_reason = ?2, refusal_detail = ?3 WHERE event_id = ?1 AND delivered_at IS NULL", event_ids,
            [reason, detail](Statement& stmt) -> std::expected<void, Error> {
                if (auto r = stmt.bind(2, reason); !r)
                {
                    return r;
                }
                return stmt.bind(3, detail);
            });
    }

    std::expected<void, Error> note_wake_attempt(Database& db, std::span<const std::int64_t> event_ids)
    {
        return for_each_event_id(
            db, "UPDATE wake_event SET attempts = attempts + 1, next_attempt_at = NULL, refusal_reason = NULL, refusal_detail = NULL "
                "WHERE event_id = ?1 AND delivered_at IS NULL",
            event_ids,
            [](Statement&) -> std::expected<void, Error> { return {}; });
    }

    std::expected<void, Error> defer_wake_events(Database& db, std::span<const std::int64_t> event_ids, std::string_view next_attempt_at)
    {
        return for_each_event_id(
            db, "UPDATE wake_event SET next_attempt_at = ?2 WHERE event_id = ?1 AND delivered_at IS NULL", event_ids,
            [next_attempt_at](Statement& stmt) { return stmt.bind(2, next_attempt_at); });
    }

    std::expected<void, Error> exhaust_wake_events(Database& db, std::span<const std::int64_t> event_ids, std::int64_t max_attempts)
    {
        return for_each_event_id(
            db, "UPDATE wake_event SET attempts = CASE WHEN attempts < ?2 THEN ?2 ELSE attempts END, next_attempt_at = NULL "
                "WHERE event_id = ?1 AND delivered_at IS NULL",
            event_ids, [max_attempts](Statement& stmt) { return stmt.bind(2, max_attempts); });
    }

    namespace
    {
        // ---- What the lead READ, derived from its tool_call rows ----

        // The orchestrator actions that count as reading a subject: a wait shows it in
        // its result, the other four name it in their own parameters.
        [[nodiscard]] bool is_read_action(std::string_view action)
        {
            return action == "wait" || action == "get" || action == "transcript" || action == "ack" || action == "delete";
        }

        struct LeadRead
        {
            std::string action;
            std::string parameters;
            std::string result;
            std::string completed_at;
        };

        // "YYYY-MM-DD HH:MM:SS" moved by `seconds` (negative = earlier); the stamp as
        // it was when it does not parse (the bound is then only less tight).
        [[nodiscard]] std::string shift_stamp(const std::string& stamp, std::int64_t seconds)
        {
            if (stamp.size() < 19 || stamp[4] != '-' || stamp[7] != '-' || stamp[10] != ' ' || stamp[13] != ':' || stamp[16] != ':')
            {
                return stamp;
            }
            const auto field = [&stamp](std::size_t at, std::size_t width, int& out) {
                const char* first = stamp.data() + at;
                const auto [end, ec] = std::from_chars(first, first + width, out);
                return ec == std::errc{} && end == first + width;
            };
            int y = 0, mo = 0, d = 0, h = 0, mi = 0, s = 0;
            if (!field(0, 4, y) || !field(5, 2, mo) || !field(8, 2, d) || !field(11, 2, h) || !field(14, 2, mi) || !field(17, 2, s))
            {
                return stamp;
            }
            using namespace std::chrono;
            const year_month_day ymd{year{y}, month{static_cast<unsigned>(mo)}, day{static_cast<unsigned>(d)}};
            if (!ymd.ok())
            {
                return stamp;
            }
            const sys_seconds at = sys_days{ymd} + hours{h} + minutes{mi} + std::chrono::seconds{s} + std::chrono::seconds{seconds};
            const sys_days day_part = floor<days>(at);
            const year_month_day out{day_part};
            const hh_mm_ss<std::chrono::seconds> tod{at - day_part};
            char buffer[32] = {};
            std::snprintf(buffer, sizeof buffer, "%04d-%02u-%02u %02lld:%02lld:%02lld", static_cast<int>(out.year()),
                static_cast<unsigned>(out.month()), static_cast<unsigned>(out.day()), static_cast<long long>(tod.hours().count()),
                static_cast<long long>(tod.minutes().count()), static_cast<long long>(tod.seconds().count()));
            return buffer;
        }

        // The `action` of an orchestrator call's parameters ("" when none can be read).
        [[nodiscard]] std::string read_action_of(const std::string& parameters)
        {
            const auto parsed = nlohmann::json::parse(parameters, nullptr, /*allow_exceptions=*/false);
            if (parsed.is_object())
            {
                if (const auto it = parsed.find("action"); it != parsed.end() && it->is_string())
                {
                    return it->get<std::string>();
                }
            }
            return {};
        }

        // Every error-free, finished orchestrator read of `session_id` that STARTED at
        // or after `since`, newest first: the whole history from there, not a fixed
        // window of calls. (A read that ended after a row's stamp started at most one
        // wait timeout before it; the caller's bound allows for that.)
        [[nodiscard]] std::expected<std::vector<LeadRead>, Error> list_lead_reads(Database& db, std::string_view session_id, const std::string& since)
        {
            auto stmt = Statement::create(
                db, "SELECT name, parameters, result, completed_at FROM tool_call WHERE session_id = ?1 AND started_at >= ?2 "
                    "AND completed_at IS NOT NULL AND (error IS NULL OR error = '') ORDER BY started_at DESC, id DESC");
            if (!stmt)
            {
                return std::unexpected(stmt.error());
            }
            if (auto r = stmt->bind(1, session_id); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = bind_text(*stmt, 2, since); !r)
            {
                return std::unexpected(r.error());
            }
            std::vector<LeadRead> reads;
            while (true)
            {
                auto row = stmt->step();
                if (!row)
                {
                    return std::unexpected(row.error());
                }
                if (!*row)
                {
                    return reads;
                }
                if (!is_mcp_tool_in_history(stmt->column_text(0), "orchestrator"))
                {
                    continue;
                }
                LeadRead read;
                read.parameters = stmt->column_is_null(1) ? std::string() : stmt->column_text(1);
                read.action = read_action_of(read.parameters);
                if (!is_read_action(read.action))
                {
                    continue;
                }
                read.result = stmt->column_is_null(2) ? std::string() : stmt->column_text(2);
                read.completed_at = stmt->column_text(3);
                reads.push_back(std::move(read));
            }
        }

        // The names a read of `row` may carry: its subject, and for an attestation or a
        // lane event the session that did it ("... by <session id>"): a lead learns of a
        // Verifier's attestation or merge by reading that Verifier.
        [[nodiscard]] std::vector<std::string> read_names_of(const WakeEventRow& row)
        {
            std::vector<std::string> names{row.subject_id};
            if (row.kind == "attestation" || row.kind == "lane")
            {
                if (const auto at = row.payload.rfind(" by "); at != std::string::npos)
                {
                    std::string actor = row.payload.substr(at + 4);
                    if (const auto end = actor.find(' '); end != std::string::npos)
                    {
                        actor.resize(end);
                    }
                    if (!actor.empty() && actor != row.subject_id)
                    {
                        names.push_back(std::move(actor));
                    }
                }
            }
            return names;
        }

        [[nodiscard]] bool read_names(const LeadRead& read, const std::vector<std::string>& names)
        {
            const std::string& haystack = read.action == "wait" ? read.result : read.parameters;
            return std::any_of(names.begin(), names.end(), [&](const std::string& name) {
                return !name.empty() && haystack.find(name) != std::string::npos;
            });
        }

        // The highest reportSeq the result shows for `subject`: {"sessionId": subject,
        // "reportSeq": n} anywhere in it, also inside a text block that is itself JSON.
        void collect_report_seq(const nlohmann::json& node, std::string_view subject, std::optional<std::int64_t>& best, int depth)
        {
            if (depth > 12)
            {
                return;
            }
            if (node.is_object())
            {
                const auto id = node.find("sessionId");
                const auto seq = node.find("reportSeq");
                if (id != node.end() && id->is_string() && id->get<std::string>() == subject && seq != node.end() && seq->is_number_integer())
                {
                    const std::int64_t n = seq->get<std::int64_t>();
                    best = best ? std::max(*best, n) : n;
                }
                for (const auto& item : node.items())
                {
                    collect_report_seq(item.value(), subject, best, depth + 1);
                }
            }
            else if (node.is_array())
            {
                for (const auto& value : node)
                {
                    collect_report_seq(value, subject, best, depth + 1);
                }
            }
            else if (node.is_string())
            {
                const auto& text = node.get_ref<const std::string&>();
                const auto first = text.find_first_not_of(" \t\r\n");
                if (first != std::string::npos && (text[first] == '{' || text[first] == '[') && text.find(subject) != std::string::npos)
                {
                    const auto inner = nlohmann::json::parse(text, nullptr, /*allow_exceptions=*/false);
                    if (!inner.is_discarded())
                    {
                        collect_report_seq(inner, subject, best, depth + 1);
                    }
                }
            }
        }

        [[nodiscard]] std::optional<std::int64_t> shown_report_seq(const LeadRead& read, const std::string& subject)
        {
            if (read.result.find(subject) == std::string::npos)
            {
                return std::nullopt;
            }
            const auto parsed = nlohmann::json::parse(read.result, nullptr, /*allow_exceptions=*/false);
            if (parsed.is_discarded())
            {
                return std::nullopt;
            }
            std::optional<std::int64_t> best;
            collect_report_seq(parsed, subject, best, 0);
            return best;
        }

        // Did a read of the lead cover the newest event of `row`? A read that ended in
        // a LATER second than the row's stamp did. One that ended in the SAME second did
        // only on exact evidence: for a report row, the read showed the reporter's
        // reportSeq at least as high as it is now. A report landing after the read in
        // that same second raised it, so that row stays and wakes the lead. Any other
        // kind stamped in the read's own second stays too (it wakes once, never lost).
        [[nodiscard]] std::expected<bool, Error> read_covers(Database& db, const WakeEventRow& row, const std::vector<LeadRead>& reads)
        {
            const std::vector<std::string> names = read_names_of(row);
            std::optional<std::int64_t> current_report_seq;
            bool report_seq_read = false;
            for (const auto& read : reads)
            {
                if (read.completed_at < row.updated_at || !read_names(read, names))
                {
                    continue;
                }
                if (read.completed_at > row.updated_at)
                {
                    return true;
                }
                if (row.kind != "report")
                {
                    continue;
                }
                if (!report_seq_read)
                {
                    report_seq_read = true;
                    auto reporter = get_agent_session(db, row.subject_id);
                    if (!reporter)
                    {
                        return std::unexpected(reporter.error());
                    }
                    if (reporter->has_value())
                    {
                        current_report_seq = (*reporter)->report_seq;
                    }
                }
                if (!current_report_seq)
                {
                    continue;
                }
                if (const auto shown = shown_report_seq(read, row.subject_id); shown && *shown >= *current_report_seq)
                {
                    return true;
                }
            }
            return false;
        }
    } // namespace

    std::expected<std::size_t, Error> retire_stale_wake_events(
        Database& db, std::string_view session_id, std::string_view sleep_requested_at, bool every_message)
    {
        const std::string target_key = WakeTarget::session(std::string(session_id)).key();
        if (target_key.size() <= 2 || sleep_requested_at.empty())
        {
            return std::size_t{0};
        }
        const std::string now = utc_text();
        auto own = own_transaction(db);
        if (!own)
        {
            return std::unexpected(own.error());
        }
        std::size_t retired = 0;

        // Messages: exactly as before (every one reached its stdin or its wait).
        {
            auto stmt = Statement::create(
                db, "UPDATE wake_event SET delivered_at = ?2 WHERE target_key = ?1 AND delivered_at IS NULL AND attempts = 0 "
                    "AND kind = 'message' AND (updated_at < ?3 OR ?4 = 1) RETURNING event_id");
            if (!stmt)
            {
                return std::unexpected(stmt.error());
            }
            if (auto r = bind_text(*stmt, 1, target_key); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = bind_text(*stmt, 2, now); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = stmt->bind(3, sleep_requested_at); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = stmt->bind(4, static_cast<std::int64_t>(every_message ? 1 : 0)); !r)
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
                ++retired;
            }
        }

        // Every other kind, per row: retired only when the lead read its subject after it.
        auto rows = list_undelivered_wake_events(db, WakeTarget::session(std::string(session_id)), std::size_t{100000});
        if (!rows)
        {
            return std::unexpected(rows.error());
        }
        std::vector<const WakeEventRow*> candidates;
        std::string oldest;
        for (const auto& row : *rows)
        {
            if (row.kind == "message" || row.attempts != 0 || row.delivered_at)
            {
                continue; // a message is handled above; a row that went into a wake always stays
            }
            candidates.push_back(&row);
            if (oldest.empty() || row.updated_at < oldest)
            {
                oldest = row.updated_at;
            }
        }
        if (!candidates.empty())
        {
            auto reads = list_lead_reads(db, session_id, shift_stamp(oldest, -kWakeReadLookbackSeconds));
            if (!reads)
            {
                return std::unexpected(reads.error());
            }
            std::vector<std::int64_t> covered;
            if (!reads->empty())
            {
                for (const WakeEventRow* row : candidates)
                {
                    auto covers = read_covers(db, *row, *reads);
                    if (!covers)
                    {
                        return std::unexpected(covers.error());
                    }
                    if (*covers)
                    {
                        covered.push_back(row->event_id);
                    }
                }
            }
            if (!covered.empty())
            {
                if (auto r = for_each_event_id(
                        db, "UPDATE wake_event SET delivered_at = ?2 WHERE event_id = ?1 AND delivered_at IS NULL AND attempts = 0", covered,
                        [&now](Statement& stmt) { return stmt.bind(2, std::string_view(now)); });
                    !r)
                {
                    return std::unexpected(r.error());
                }
                retired += covered.size();
            }
        }
        if (*own)
        {
            if (auto r = (**own).commit(); !r)
            {
                return std::unexpected(r.error());
            }
        }
        return retired;
    }

    // Every undelivered row of `from` becomes `to_session`'s, in one transaction.
    static std::expected<std::size_t, Error> readdress_wake_events(Database& db, const WakeTarget& from, std::string_view to_session)
    {
        const WakeTarget to = WakeTarget::session(std::string(to_session));
        auto own = own_transaction(db);
        if (!own)
        {
            return std::unexpected(own.error());
        }
        auto rows = list_undelivered_wake_events(db, from, std::size_t{100000});
        if (!rows)
        {
            return std::unexpected(rows.error());
        }
        const std::string to_key = to.key();
        const std::string now = utc_text();
        std::size_t moved = 0;
        for (const WakeEventRow& row : *rows)
        {
            auto existing = find_pending(db, row.kind, row.subject_id, to_key);
            if (!existing)
            {
                return std::unexpected(existing.error());
            }
            if (*existing)
            {
                auto fold = Statement::create(
                    db, "UPDATE wake_event SET repeat_count = repeat_count + ?2, attempts = CASE WHEN attempts < 1 THEN 1 ELSE attempts END "
                        "WHERE event_id = ?1");
                if (!fold)
                {
                    return std::unexpected(fold.error());
                }
                if (auto r = fold->bind(1, **existing); !r)
                {
                    return std::unexpected(r.error());
                }
                if (auto r = fold->bind(2, row.repeat_count); !r)
                {
                    return std::unexpected(r.error());
                }
                if (auto r = fold->step(); !r)
                {
                    return std::unexpected(r.error());
                }
                auto done = Statement::create(db, "UPDATE wake_event SET delivered_at = ?2 WHERE event_id = ?1");
                if (!done)
                {
                    return std::unexpected(done.error());
                }
                if (auto r = done->bind(1, row.event_id); !r)
                {
                    return std::unexpected(r.error());
                }
                if (auto r = done->bind(2, std::string_view(now)); !r)
                {
                    return std::unexpected(r.error());
                }
                if (auto r = done->step(); !r)
                {
                    return std::unexpected(r.error());
                }
            }
            else
            {
                auto update = Statement::create(
                    db, "UPDATE wake_event SET target_session_id = ?2, target_key = ?3, attempts = CASE WHEN attempts < 1 THEN 1 ELSE attempts END "
                        "WHERE event_id = ?1");
                if (!update)
                {
                    return std::unexpected(update.error());
                }
                if (auto r = update->bind(1, row.event_id); !r)
                {
                    return std::unexpected(r.error());
                }
                if (auto r = update->bind(2, to_session); !r)
                {
                    return std::unexpected(r.error());
                }
                if (auto r = update->bind(3, std::string_view(to_key)); !r)
                {
                    return std::unexpected(r.error());
                }
                if (auto r = update->step(); !r)
                {
                    return std::unexpected(r.error());
                }
            }
            ++moved;
        }
        if (*own)
        {
            if (auto r = (**own).commit(); !r)
            {
                return std::unexpected(r.error());
            }
        }
        return moved;
    }

    std::expected<std::size_t, Error> move_wake_events(Database& db, std::string_view from_session, std::string_view to_session)
    {
        const WakeTarget from = WakeTarget::session(std::string(from_session));
        const WakeTarget to = WakeTarget::session(std::string(to_session));
        if (from.key().size() <= 2 || to.key().size() <= 2 || from.key() == to.key())
        {
            return std::size_t{0};
        }
        return readdress_wake_events(db, from, to_session);
    }

    std::expected<void, Error> keep_wake_events_past_next_sleep(Database& db, std::string_view session_id)
    {
        auto stmt = Statement::create(db, "UPDATE wake_event SET attempts = 1, refusal_reason = NULL, refusal_detail = NULL WHERE target_key = ?1 AND delivered_at IS NULL AND attempts = 0");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        const std::string target_key = WakeTarget::session(std::string(session_id)).key();
        if (auto r = bind_text(*stmt, 1, target_key); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = stmt->step(); !r)
        {
            return std::unexpected(r.error());
        }
        return {};
    }

    namespace
    {
        // The node a session reports to, read from
        // the revision the session was launched under. Nullopt when the session
        // has no node, or it reports to the user (the user is reached through the
        // Inbox, not by a wake event).
        [[nodiscard]] std::optional<std::pair<std::int64_t, std::string>> reports_to_node_of(Database& db, std::string_view session_id)
        {
            auto row = get_agent_session(db, session_id);
            if (!row || !row->has_value())
            {
                return std::nullopt;
            }
            const auto& session = **row;
            if (!session.org_chart_id || session.org_node.empty() || session.org_node == kOrgNodeUnassigned)
            {
                return std::nullopt;
            }
            auto charts = list_org_charts(db, session.workspace_id);
            if (!charts)
            {
                return std::nullopt;
            }
            const auto header = std::find_if(charts->begin(), charts->end(), [&](const auto& c) { return c.chart_id == *session.org_chart_id; });
            if (header == charts->end())
            {
                return std::nullopt;
            }
            auto raw = export_org_chart(db, session.workspace_id, header->name, session.org_chart_revision);
            if (!raw || !raw->has_value())
            {
                return std::nullopt;
            }
            auto chart = parse_org_chart(**raw);
            if (!chart)
            {
                return std::nullopt;
            }
            const auto has_node = [&](std::string_view id) {
                return std::any_of(chart->nodes.begin(), chart->nodes.end(), [&](const auto& n) { return n.id == id; });
            };
            const auto own = std::find_if(chart->nodes.begin(), chart->nodes.end(), [&](const auto& n) { return n.id == session.org_node; });
            if (own == chart->nodes.end() || !has_node(own->reports_to))
            {
                return std::nullopt;
            }
            return std::pair{*session.org_chart_id, own->reports_to};
        }
    } // namespace

    std::optional<WakeTarget> wake_lead_of(Database& db, std::string_view session_id)
    {
        if (session_id.empty())
        {
            return std::nullopt;
        }
        std::optional<std::string> parent;
        auto backlinks = list_backlinks(db, "session", session_id);
        if (backlinks)
        {
            for (const auto& back : *backlinks)
            {
                if (back.owner_kind == "session" && back.relation == "spawned_by" && !back.owner_id.empty())
                {
                    parent = back.owner_id;
                    break;
                }
            }
        }

        // A bound session's event wakes its
        // reportsTo node's live session. The lead that launched it wins when it
        // sits on that node (six Overseers can share one), and is the fallback
        // whenever the node has nobody to pick (an event is never lost to a chart
        // that is not staffed).
        if (const auto reports_to = reports_to_node_of(db, session_id))
        {
            const std::string& node = reports_to->second;
            auto live = list_live_org_node_sessions(db, reports_to->first, node);
            if (live)
            {
                const auto on_node = [&](std::string id) {
                    WakeTarget target = WakeTarget::session(std::move(id));
                    target.node = node;
                    return target;
                };
                if (parent && std::find(live->begin(), live->end(), *parent) != live->end())
                {
                    return on_node(*parent);
                }
                if (live->size() == 1 || (!live->empty() && !parent))
                {
                    return on_node(live->front()); // several and no parent: the oldest
                }
                if (live->empty() && !parent)
                {
                    return WakeTarget::chart_node(reports_to->first, node); // durable, for whoever takes the node
                }
            }
        }
        return parent ? std::optional<WakeTarget>(WakeTarget::session(*parent)) : std::nullopt;
    }

    std::expected<bool, Error> has_chart_node_wake_events(Database& db)
    {
        auto stmt = Statement::create(db, "SELECT 1 FROM wake_event WHERE delivered_at IS NULL AND target_session_id IS NULL LIMIT 1");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        auto row = stmt->step();
        if (!row)
        {
            return std::unexpected(row.error());
        }
        return *row;
    }

    namespace
    {
        // Who takes an event addressed to `node` on this chart: the node's oldest live
        // session (false), else the first one up its reportsTo line (true). Nullopt = nobody yet.
        [[nodiscard]] std::optional<std::pair<std::string, bool>> chart_node_holder(Database& db, std::int64_t chart_id, const std::string& node)
        {
            std::optional<LoadedOrgChart> loaded;
            std::vector<std::string> visited;
            std::string at = node;
            while (std::find(visited.begin(), visited.end(), at) == visited.end())
            {
                visited.push_back(at);
                auto live = list_live_org_node_sessions(db, chart_id, at);
                if (!live)
                {
                    return std::nullopt;
                }
                if (!live->empty())
                {
                    return std::pair{live->front(), visited.size() > 1};
                }
                if (!loaded)
                {
                    auto newest = load_newest_org_chart(db, chart_id);
                    if (!newest || !newest->has_value())
                    {
                        return std::nullopt;
                    }
                    loaded = std::move(**newest);
                }
                const auto& nodes = loaded->chart.nodes;
                const auto here = std::find_if(nodes.begin(), nodes.end(), [&](const auto& n) { return n.id == at; });
                if (here == nodes.end())
                {
                    return std::nullopt;
                }
                at = here->reports_to; // the user's id is on no session: the line ends there
            }
            return std::nullopt;
        }

        // "n:<chart id>/<node id>" -> the chart id. Nullopt = not that shape.
        [[nodiscard]] std::optional<std::int64_t> chart_id_of_node_key(std::string_view key, std::string_view node)
        {
            const std::size_t tail = node.size() + 1;
            if (key.size() <= 2 + tail || !key.starts_with("n:") || key[key.size() - tail] != '/' || key.substr(key.size() - node.size()) != node)
            {
                return std::nullopt;
            }
            const std::string_view digits = key.substr(2, key.size() - 2 - tail);
            std::int64_t chart_id = 0;
            const auto parsed = std::from_chars(digits.data(), digits.data() + digits.size(), chart_id);
            if (parsed.ec != std::errc{} || parsed.ptr != digits.data() + digits.size())
            {
                return std::nullopt;
            }
            return chart_id;
        }
    } // namespace

    std::expected<std::vector<ChartNodeWakeRoute>, Error> route_chart_node_wake_events(Database& db)
    {
        std::vector<std::pair<std::string, std::string>> waiting; // (target_key, target_node)
        {
            auto stmt = Statement::create(db,
                "SELECT DISTINCT target_key, target_node FROM wake_event WHERE delivered_at IS NULL AND target_session_id IS NULL ORDER BY target_key");
            if (!stmt)
            {
                return std::unexpected(stmt.error());
            }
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
                waiting.emplace_back(stmt->column_text(0), stmt->column_text(1));
            }
        }

        std::vector<ChartNodeWakeRoute> routed;
        for (const auto& [key, node] : waiting)
        {
            std::optional<std::pair<std::string, bool>> holder;
            WakeTarget from = WakeTarget::chart_node(node);
            if (key != from.key())
            {
                const auto chart_id = chart_id_of_node_key(key, node);
                if (!chart_id)
                {
                    continue;
                }
                from = WakeTarget::chart_node(*chart_id, node);
                holder = chart_node_holder(db, *chart_id, node);
            }
            else
            {
                auto charts = list_live_org_node_charts(db, node);
                if (!charts)
                {
                    return std::unexpected(charts.error());
                }
                if (charts->size() != 1)
                {
                    continue; // nobody, or the row cannot say which chart it meant
                }
                auto live = list_live_org_node_sessions(db, charts->front(), node);
                if (!live)
                {
                    return std::unexpected(live.error());
                }
                if (!live->empty())
                {
                    holder = std::pair{live->front(), false};
                }
            }
            if (!holder)
            {
                continue;
            }
            auto moved = readdress_wake_events(db, from, holder->first);
            if (!moved)
            {
                return std::unexpected(moved.error());
            }
            routed.push_back(ChartNodeWakeRoute{.node = node, .session_id = holder->first, .moved = *moved, .via_reports_to = holder->second});
        }
        return routed;
    }

    // WHY A RECORD WAS LOST. Every producer runs on the writer thread (a WriteQueue job), but
    // AFTER its producing write has already committed on its own (a report, a link, a
    // ruling): record_wake_event then opens its OWN transaction, BEGIN IMMEDIATE, on the
    // writer connection (busy_timeout kWriterBusyTimeoutMs = 1 s). When another connection
    // (ingest, a reap or backup tick, another process on the same file) held the write lock
    // longer than that, BEGIN failed with SQLITE_BUSY, and the best-effort wrapper below
    // logged and swallowed it: the job returned success, so the WriteQueue's own
    // retry_on_busy never saw the BUSY, and re-running that job would repeat the producing
    // write anyway. Hence: the retry lives here, bounded, and a record that still cannot get
    // the lock is parked, not dropped.
    namespace
    {
        std::mutex g_retry_testing_mutex;
        std::optional<WakeRecordRetryForTesting> g_retry_testing;
        // Set once any connection of this process parked a record: until then no replay
        // query runs at all (Postgres, or a SQLite run that never met a lock, pays nothing).
        std::atomic<bool> g_parked_any{false};

        // The connection-private parking table. TEMP: it lives in the connection's own
        // temp database, so it can be written while ANOTHER connection holds the main
        // database's write lock (which is exactly when it is needed), it is never part of
        // the schema, and it dies with the connection.
        constexpr std::string_view kParkedTableDdl =
            "CREATE TEMP TABLE IF NOT EXISTS kaarne_wake_record_parked (kind TEXT NOT NULL, target_session_id TEXT, target_node TEXT, "
            "chart_id INTEGER, subject_id TEXT NOT NULL, payload TEXT NOT NULL, parked_at TEXT NOT NULL)";

        [[nodiscard]] WakeRecordFailureCounts parse_failure_counts(const std::optional<std::string>& stored)
        {
            WakeRecordFailureCounts counts;
            if (!stored)
            {
                return counts;
            }
            const auto parsed = nlohmann::json::parse(*stored, nullptr, /*allow_exceptions=*/false);
            if (!parsed.is_object())
            {
                return counts;
            }
            const auto number = [&](const char* key) {
                const auto it = parsed.find(key);
                return it != parsed.end() && it->is_number_integer() ? it->get<std::int64_t>() : std::int64_t{0};
            };
            const auto text = [&](const char* key) {
                const auto it = parsed.find(key);
                return it != parsed.end() && it->is_string() ? it->get<std::string>() : std::string();
            };
            counts.busy_retried = number("busyRetried");
            counts.gave_up = number("gaveUp");
            counts.replayed = number("replayed");
            counts.last_failed_at = text("lastFailedAt");
            counts.last_kind = text("lastKind");
            counts.last_subject = text("lastSubject");
            return counts;
        }

        // Adds to the kaarne_meta counter (kWakeRecordFailuresMetaKey). The caller decides
        // the transaction: inside the replay's, or autocommit right after a retried record.
        [[nodiscard]] std::expected<void, Error> bump_failure_counts(Database& db, std::int64_t busy_retried, std::int64_t gave_up,
            std::int64_t replayed, std::string_view last_failed_at, std::string_view last_kind, std::string_view last_subject)
        {
            auto stored = get_meta(db, kWakeRecordFailuresMetaKey);
            if (!stored)
            {
                return std::unexpected(stored.error());
            }
            WakeRecordFailureCounts counts = parse_failure_counts(*stored);
            counts.busy_retried += busy_retried;
            counts.gave_up += gave_up;
            counts.replayed += replayed;
            if (!last_failed_at.empty())
            {
                counts.last_failed_at = std::string(last_failed_at);
                counts.last_kind = std::string(last_kind);
                counts.last_subject = std::string(last_subject);
            }
            const nlohmann::json value{{"busyRetried", counts.busy_retried}, {"gaveUp", counts.gave_up}, {"replayed", counts.replayed},
                {"lastFailedAt", counts.last_failed_at}, {"lastKind", counts.last_kind}, {"lastSubject", counts.last_subject}};
            return set_meta(db, kWakeRecordFailuresMetaKey, value.dump());
        }

        // Keeps a record the bound gave up on, on this connection, for the next replay.
        [[nodiscard]] std::expected<void, Error> park_record(
            Database& db, const WakeTarget& target, std::string_view kind, std::string_view subject_id, const std::string& payload)
        {
            if (auto r = db.execute(std::string(kParkedTableDdl) + ";"); !r)
            {
                return std::unexpected(r.error());
            }
            auto insert = Statement::create(
                db, "INSERT INTO kaarne_wake_record_parked (kind, target_session_id, target_node, chart_id, subject_id, payload, parked_at) "
                    "VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7)");
            if (!insert)
            {
                return std::unexpected(insert.error());
            }
            const auto bind_opt = [&](int index, const std::optional<std::string>& value) -> std::expected<void, Error> {
                return value && !value->empty() ? insert->bind(index, std::string_view(*value)) : insert->bind_null(index);
            };
            if (auto r = insert->bind(1, kind); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = bind_opt(2, target.session_id); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = bind_opt(3, target.node); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = target.chart_id ? insert->bind(4, *target.chart_id) : insert->bind_null(4); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = insert->bind(5, subject_id); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = insert->bind(6, std::string_view(payload)); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = insert->bind(7, std::string_view(utc_text())); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = insert->step(); !r)
            {
                return std::unexpected(r.error());
            }
            g_parked_any.store(true);
            return {};
        }
    } // namespace

    void set_wake_record_retry_for_testing(std::optional<WakeRecordRetryForTesting> testing)
    {
        std::lock_guard lock(g_retry_testing_mutex);
        g_retry_testing = std::move(testing);
    }

    std::expected<WakeRecordFailureCounts, Error> wake_record_failure_counts(Database& db)
    {
        auto stored = get_meta(db, kWakeRecordFailuresMetaKey);
        if (!stored)
        {
            return std::unexpected(stored.error());
        }
        return parse_failure_counts(*stored);
    }

    std::expected<std::size_t, Error> replay_parked_wake_records(Database& db)
    {
        if (!g_parked_any.load() || db.in_transaction())
        {
            return std::size_t{0};
        }
        if (auto r = db.execute(std::string(kParkedTableDdl) + ";"); !r)
        {
            return std::unexpected(r.error());
        }
        struct Parked
        {
            std::string kind;
            WakeTarget target;
            std::string subject_id;
            std::string payload;
            std::string parked_at;
        };
        std::vector<Parked> parked;
        {
            auto select = Statement::create(
                db, "SELECT kind, target_session_id, target_node, chart_id, subject_id, payload, parked_at FROM kaarne_wake_record_parked ORDER BY parked_at");
            if (!select)
            {
                return std::unexpected(select.error());
            }
            while (true)
            {
                auto row = select->step();
                if (!row)
                {
                    return std::unexpected(row.error());
                }
                if (!*row)
                {
                    break;
                }
                Parked p;
                p.kind = select->column_text(0);
                if (!select->column_is_null(1))
                {
                    p.target.session_id = select->column_text(1);
                }
                if (!select->column_is_null(2))
                {
                    p.target.node = select->column_text(2);
                }
                if (!select->column_is_null(3))
                {
                    p.target.chart_id = select->column_int64(3);
                }
                p.subject_id = select->column_text(4);
                p.payload = select->column_text(5);
                p.parked_at = select->column_text(6);
                parked.push_back(std::move(p));
            }
        }
        if (parked.empty())
        {
            return std::size_t{0};
        }
        // One transaction: every parked record, the delete of the parking rows (temp) and
        // the counter, all or nothing -- a replay that meets the lock again leaves them
        // parked for the next one, so nothing is recorded twice.
        auto transaction = Transaction::begin(db);
        if (!transaction)
        {
            return std::unexpected(transaction.error());
        }
        for (const auto& p : parked)
        {
            if (auto recorded = record_wake_event(db, p.kind, p.target, p.subject_id, p.payload); !recorded)
            {
                return std::unexpected(recorded.error());
            }
        }
        if (auto r = db.execute("DELETE FROM kaarne_wake_record_parked;"); !r)
        {
            return std::unexpected(r.error());
        }
        const auto n = static_cast<std::int64_t>(parked.size());
        if (auto r = bump_failure_counts(db, 0, n, n, parked.back().parked_at, parked.back().kind, parked.back().subject_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = transaction->commit(); !r)
        {
            return std::unexpected(r.error());
        }
        std::cerr << "Kaarne: wake_event replayed " << parked.size() << " parked record(s) (" << kWakeRecordFailuresMetaKey << ")" << std::endl;
        return parked.size();
    }

    namespace
    {
        bool record_best_effort(Database& db, const WakeTarget& target, std::string_view kind, std::string_view subject_id, std::string_view payload)
        {
            // The payload is ids + one line, never content: one line, clipped to the cap.
            std::string line(payload.substr(0, kWakeEventPayloadMaxBytes));
            std::replace_if(line.begin(), line.end(), [](char c) { return c == '\n' || c == '\r'; }, ' ');

            // Inside the caller's transaction the write lock is already held: nothing to wait
            // for, and a failure there cannot be retried on its own (the caller's rollback
            // decides). Outside it, this record owns its transaction and may retry.
            const bool own = !db.in_transaction();
            std::optional<WakeRecordRetryForTesting> testing;
            {
                std::lock_guard lock(g_retry_testing_mutex);
                testing = g_retry_testing;
            }
            const auto backoff = testing && testing->backoff ? *testing->backoff : kWakeRecordRetryBackoff;
            Error last;
            int attempt = 1;
            for (;; ++attempt)
            {
                auto recorded = record_wake_event(db, kind, target, subject_id, line);
                if (recorded)
                {
                    if (own && attempt > 1)
                    {
                        // The lock is free now: count the retry where a reader can see it.
                        if (auto counted = bump_failure_counts(db, 1, 0, 0, {}, {}, {}); !counted)
                        {
                            std::cerr << "Kaarne: wake_event retry counter not written (" << counted.error().message << ")" << std::endl;
                        }
                    }
                    if (own)
                    {
                        // The lock is free now: what an earlier record had to park goes in too.
                        if (auto replayed = replay_parked_wake_records(db); !replayed)
                        {
                            std::cerr << "Kaarne: wake_event parked records not replayed yet (" << replayed.error().message
                                      << "); kept for the next record" << std::endl;
                        }
                    }
                    return true;
                }
                last = recorded.error();
                if (!own || !is_busy(last) || attempt >= kWakeRecordMaxAttempts)
                {
                    break;
                }
                if (testing && testing->after_busy_attempt)
                {
                    testing->after_busy_attempt(attempt);
                }
                std::this_thread::sleep_for(backoff);
            }
            if (!own || !is_busy(last))
            {
                std::cerr << "Kaarne: wake_event record failed kind=" << kind << " subject=" << subject_id << " (" << last.message
                          << "); the producing write stands either way" << std::endl;
                return false;
            }
            // The bound is spent and the lock is still held elsewhere: park it on this
            // connection; the next record replays it and counts it (kaarne_meta).
            auto parked = park_record(db, target, kind, subject_id, line);
            std::cerr << "Kaarne: wake_event record gave up after " << attempt << " attempt(s) kind=" << kind << " subject=" << subject_id << " ("
                      << last.message << "); " << (parked ? "parked for replay, counted in " : "NOT parked (" + parked.error().message + "), counted in ")
                      << kWakeRecordFailuresMetaKey << "; the producing write stands either way" << std::endl;
            // Each parked row is one give-up: the replay counts it (gaveUp) when it records it.
            return false;
        }
    } // namespace

    bool wake_lead(Database& db, std::string_view origin_session_id, std::string_view kind, std::string_view subject_id, std::string_view payload)
    {
        auto target = wake_lead_of(db, origin_session_id);
        if (!target)
        {
            return false; // a root session has no lead to wake
        }
        return record_best_effort(db, *target, kind, subject_id, payload);
    }

    std::expected<void, Error> record_message_for_sleeper(
        Database& db, std::string_view session_id, std::string_view text, std::string_view from, std::string_view thread_id)
    {
        const std::string sender = from.empty() ? std::string("operator") : std::string(from);
        auto own = own_transaction(db);
        if (!own)
        {
            return std::unexpected(own.error());
        }
        InboundMessage message;
        message.text = std::string(text);
        message.from = sender;
        message.thread_id = std::string(thread_id);
        if (auto recorded = record_inbound_messages(db, session_id, {message}); !recorded)
        {
            return std::unexpected(recorded.error());
        }
        const std::string subject = thread_id.empty() ? sender : std::string(thread_id);
        if (auto recorded = record_wake_event(db, "message", WakeTarget::session(std::string(session_id)), subject,
                "message for " + std::string(session_id) + " from " + sender);
            !recorded)
        {
            return std::unexpected(recorded.error());
        }
        if (sender == "user")
        {
            if (auto poked = record_wake_event(db, "poke", WakeTarget::session(std::string(session_id)), "poke:message:" + subject, "a human wrote to this session");
                !poked)
            {
                return std::unexpected(poked.error());
            }
        }
        if (*own)
        {
            if (auto r = (**own).commit(); !r)
            {
                return std::unexpected(r.error());
            }
        }
        return {};
    }

    bool wake_session(Database& db, std::string_view session_id, std::string_view kind, std::string_view subject_id, std::string_view payload)
    {
        if (session_id.empty())
        {
            return false;
        }
        return record_best_effort(db, WakeTarget::session(std::string(session_id)), kind, subject_id, payload);
    }
} // namespace kaarne::Storage
