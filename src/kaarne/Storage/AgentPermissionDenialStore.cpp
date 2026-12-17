// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Storage/AgentPermissionDenialStore.hpp"

#include "kaarne/Storage/Statement.hpp"

#include <algorithm>
#include <unordered_set>

namespace kaarne::Storage
{
    namespace
    {
        [[nodiscard]] std::optional<std::string> optional_column_text(const Statement& stmt, int index)
        {
            if (stmt.column_is_null(index))
            {
                return std::nullopt;
            }
            return stmt.column_text(index);
        }

        [[nodiscard]] AgentPermissionDenialRow row_from_statement(const Statement& stmt)
        {
            return AgentPermissionDenialRow{
                .denial_id = stmt.column_int64(0),
                .session_id = stmt.column_text(1),
                .tool_name = stmt.column_text(2),
                .tool_input = stmt.column_text(3),
                .reason = optional_column_text(stmt, 4),
                .created_at = stmt.column_text(5),
            };
        }

        constexpr std::string_view kSelectColumns = "denial_id, session_id, tool_name, tool_input, reason, created_at";

        // Same chunking discipline AgentSessionJson.cpp's own
        // batch_session_backlinks uses for its IN(...) lists — comfortably
        // under SQLITE_MAX_VARIABLE_NUMBER (32,766 on the bundled 3.53
        // amalgamation) even doubled for the two-query batch below, with a
        // lot of headroom for the limit to move between SQLite versions.
        constexpr std::size_t kMaxIdsPerQuery = 2000;

        [[nodiscard]] std::string in_placeholders(std::size_t count)
        {
            std::string out;
            out.reserve(count * 2);
            for (std::size_t i = 0; i < count; ++i)
            {
                out += (i == 0) ? "?" : ", ?";
            }
            return out;
        }

        [[nodiscard]] std::expected<void, Error> get_permission_denial_summaries_chunk(
            Database& db, const std::vector<std::string>& ids, std::unordered_map<std::string, AgentPermissionDenialSummary>& out)
        {
            const std::string placeholders = in_placeholders(ids.size());

            // Query 1: a grouped count over the whole chunk — one query,
            // not one per session.
            {
                auto stmt = Statement::create(
                    db,
                    "SELECT session_id, COUNT(*) FROM agent_permission_denial WHERE session_id IN (" + placeholders +
                        ") GROUP BY session_id");
                if (!stmt)
                {
                    return std::unexpected(stmt.error());
                }
                int index = 1;
                for (const auto& id : ids)
                {
                    if (auto r = stmt->bind(index++, id); !r)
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
                    out[stmt->column_text(0)].count = stmt->column_int64(1);
                }
            }

            // Query 2: the newest row per session_id in the chunk — a
            // session's own MAX(denial_id) is unambiguous (autoincrement
            // rowid, strictly increasing, never reused) so this is one
            // real query, not a per-session "ORDER BY ... LIMIT 1".
            {
                auto stmt = Statement::create(
                    db,
                    "SELECT " + std::string(kSelectColumns) +
                        " FROM agent_permission_denial WHERE denial_id IN ("
                        "SELECT MAX(denial_id) FROM agent_permission_denial WHERE session_id IN (" +
                        placeholders + ") GROUP BY session_id)");
                if (!stmt)
                {
                    return std::unexpected(stmt.error());
                }
                int index = 1;
                for (const auto& id : ids)
                {
                    if (auto r = stmt->bind(index++, id); !r)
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
                    auto parsed = row_from_statement(*stmt);
                    out[parsed.session_id].last = std::move(parsed);
                }
            }
            return {};
        }
    } // namespace

    std::expected<std::int64_t, Error> create_permission_denial(
        Database& db, std::string_view session_id, std::string_view tool_name, std::string_view tool_input,
        std::optional<std::string_view> reason)
    {
        if (session_id.empty())
        {
            return std::unexpected(Error{.code = 0, .message = "create_permission_denial: session_id must not be empty"});
        }
        if (tool_name.empty())
        {
            return std::unexpected(Error{.code = 0, .message = "create_permission_denial: tool_name must not be empty"});
        }

        auto insert = Statement::create(
            db,
            "INSERT INTO agent_permission_denial (session_id, tool_name, tool_input, reason, created_at) "
            "VALUES (?, ?, ?, ?, {NOW}) RETURNING denial_id");
        if (!insert)
        {
            return std::unexpected(insert.error());
        }
        if (auto r = insert->bind(1, session_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = insert->bind(2, tool_name); !r)
        {
            return std::unexpected(r.error());
        }
        // tool_input is NOT NULL in the schema — an empty string is the
        // honest shape for "no tool_input was supplied", same as
        // create_permission_request's own tool_input.
        if (auto r = insert->bind(3, tool_input); !r)
        {
            return std::unexpected(r.error());
        }
        if (reason)
        {
            if (auto r = insert->bind(4, *reason); !r)
            {
                return std::unexpected(r.error());
            }
        }
        else if (auto r = insert->bind_null(4); !r)
        {
            return std::unexpected(r.error());
        }
        // RETURNING denial_id (the INTEGER PRIMARY KEY rowid alias,
        // so the value the former follow-up SELECT last_insert_rowid() read)
        // instead of the SQLite-only function. Stepped to DONE so the
        // statement completes -- and an autocommit write commits -- here,
        // with any error surfacing through step(), not in the destructor.
        auto row = insert->step();
        if (!row)
        {
            return std::unexpected(row.error());
        }
        if (!*row)
        {
            return std::unexpected(Error{.code = 0, .message = "create_permission_denial: INSERT returned no id"});
        }
        const std::int64_t id = insert->column_int64(0);
        for (;;)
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
        return id;
    }

    std::expected<std::vector<AgentPermissionDenialRow>, Error> list_permission_denials(Database& db, std::string_view session_id)
    {
        auto select = Statement::create(
            db,
            "SELECT " + std::string(kSelectColumns) + " FROM agent_permission_denial WHERE session_id = ? ORDER BY denial_id DESC");
        if (!select)
        {
            return std::unexpected(select.error());
        }
        if (auto r = select->bind(1, session_id); !r)
        {
            return std::unexpected(r.error());
        }

        std::vector<AgentPermissionDenialRow> out;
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
            out.push_back(row_from_statement(*select));
        }
        return out;
    }

    std::expected<AgentPermissionDenialSummary, Error> get_permission_denial_summary(Database& db, std::string_view session_id)
    {
        auto summaries = get_permission_denial_summaries(db, {std::string(session_id)});
        if (!summaries)
        {
            return std::unexpected(summaries.error());
        }
        if (auto found = summaries->find(std::string(session_id)); found != summaries->end())
        {
            return found->second;
        }
        return AgentPermissionDenialSummary{};
    }

    std::expected<std::unordered_map<std::string, AgentPermissionDenialSummary>, Error> get_permission_denial_summaries(
        Database& db, const std::vector<std::string>& session_ids)
    {
        std::unordered_map<std::string, AgentPermissionDenialSummary> out;
        if (session_ids.empty())
        {
            return out;
        }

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

        for (std::size_t offset = 0; offset < ids.size(); offset += kMaxIdsPerQuery)
        {
            const std::size_t end = std::min(offset + kMaxIdsPerQuery, ids.size());
            const std::vector<std::string> chunk(
                ids.begin() + static_cast<std::ptrdiff_t>(offset), ids.begin() + static_cast<std::ptrdiff_t>(end));
            if (auto r = get_permission_denial_summaries_chunk(db, chunk, out); !r)
            {
                return std::unexpected(r.error());
            }
        }
        return out;
    }
} // namespace kaarne::Storage
