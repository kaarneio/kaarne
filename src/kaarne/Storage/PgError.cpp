// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Storage/PgError.hpp"

// See PgError.hpp.

namespace kaarne::Storage::Pg
{
    int error_code(std::string_view sqlstate)
    {
        if (sqlstate == "40001" || sqlstate == "40P01" || sqlstate == "55P03")
        {
            return kCodeBusy;
        }
        if (sqlstate.substr(0, 2) == "23")
        {
            return kCodeConstraint;
        }
        return kCodeError;
    }

    std::string constraint_message(std::string_view sqlstate, std::string_view table, std::string_view column, std::string_view constraint,
                                   std::string_view detail)
    {
        const std::string t(table);
        if (sqlstate == "23505")
        {
            // detail: Key (a, b)=(x, y) already exists.
            std::string columns;
            const auto open = detail.find("Key (");
            const auto close = open == std::string_view::npos ? std::string_view::npos : detail.find(")=", open);
            if (open != std::string_view::npos && close != std::string_view::npos)
            {
                std::string_view list = detail.substr(open + 5, close - open - 5);
                while (!list.empty())
                {
                    const auto comma = list.find(',');
                    std::string_view one = list.substr(0, comma);
                    while (!one.empty() && one.front() == ' ')
                    {
                        one.remove_prefix(1);
                    }
                    columns += (columns.empty() ? "" : ", ") + t + "." + std::string(one);
                    if (comma == std::string_view::npos)
                    {
                        break;
                    }
                    list.remove_prefix(comma + 1);
                }
            }
            return "UNIQUE constraint failed: " + (columns.empty() ? t + "." + std::string(constraint) : columns);
        }
        if (sqlstate == "23502")
        {
            return "NOT NULL constraint failed: " + t + "." + std::string(column);
        }
        if (sqlstate == "23503")
        {
            return "FOREIGN KEY constraint failed";
        }
        if (sqlstate == "23514")
        {
            return "CHECK constraint failed: " + std::string(constraint);
        }
        if (sqlstate.substr(0, 2) == "23")
        {
            return "constraint failed";
        }
        return {};
    }

    std::string sql_head(std::string_view sql)
    {
        std::string head(sql.substr(0, 200));
        for (char& c : head)
        {
            if (c == '\n' || c == '\r' || c == '\t')
            {
                c = ' ';
            }
        }
        return head;
    }

    std::string error_message(std::string_view sqlstate, std::string_view primary, std::string_view detail, std::string_view table,
                              std::string_view column, std::string_view constraint, std::string_view sql)
    {
        const std::string constraint_text = constraint_message(sqlstate, table, column, constraint, detail);
        std::string message;
        if (!constraint_text.empty())
        {
            message = constraint_text + " (";
        }
        message += "postgres " + (sqlstate.empty() ? std::string("?????") : std::string(sqlstate)) + ": " +
                   (primary.empty() ? std::string("unknown error") : std::string(primary));
        if (!detail.empty())
        {
            message += " -- " + std::string(detail);
        }
        if (!constraint_text.empty())
        {
            message += ")";
        }
        if (!sql.empty())
        {
            message += " [sql: " + sql_head(sql) + "]";
        }
        return message;
    }
} // namespace kaarne::Storage::Pg
