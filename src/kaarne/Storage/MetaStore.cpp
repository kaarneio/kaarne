// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Storage/MetaStore.hpp"

// See the header.

#include "kaarne/Storage/Statement.hpp"

#include <nlohmann/json.hpp>

namespace kaarne::Storage
{
    std::expected<std::optional<std::string>, Error> get_meta(Database& db, std::string_view key)
    {
        auto stmt = Statement::create(db, "SELECT value FROM kaarne_meta WHERE key = ?1");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = stmt->bind(1, key); !r)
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

    std::expected<void, Error> set_meta(Database& db, std::string_view key, std::string_view value)
    {
        auto stmt = Statement::create(
            db, "INSERT INTO kaarne_meta (key, value) VALUES (?1, ?2) ON CONFLICT(key) DO UPDATE SET value = excluded.value");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = stmt->bind(1, key); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = stmt->bind(2, value); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto stepped = stmt->step(); !stepped)
        {
            return std::unexpected(stepped.error());
        }
        return {};
    }

    std::expected<int, Error> delete_meta(Database& db, std::string_view key)
    {
        auto stmt = Statement::create(db, "DELETE FROM kaarne_meta WHERE key = ?1");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = stmt->bind(1, key); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto stepped = stmt->step(); !stepped)
        {
            return std::unexpected(stepped.error());
        }
        return db.changes();
    }

    std::expected<std::vector<std::pair<std::string, std::string>>, Error> list_meta_prefix(Database& db, std::string_view prefix)
    {
        auto stmt = Statement::create(db, "SELECT key, value FROM kaarne_meta WHERE substr(key, 1, length(?1)) = ?1 ORDER BY key");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = stmt->bind(1, prefix); !r)
        {
            return std::unexpected(r.error());
        }
        std::vector<std::pair<std::string, std::string>> out;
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
            out.emplace_back(stmt->column_text(0), stmt->column_text(1));
        }
        return out;
    }

    std::expected<int, Error> delete_meta_prefix(Database& db, std::string_view prefix)
    {
        if (prefix.empty())
        {
            return std::unexpected(Error{.code = 0, .message = "delete_meta_prefix: an empty prefix would delete every kaarne_meta row"});
        }
        auto stmt = Statement::create(db, "DELETE FROM kaarne_meta WHERE substr(key, 1, length(?1)) = ?1");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = stmt->bind(1, prefix); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto stepped = stmt->step(); !stepped)
        {
            return std::unexpected(stepped.error());
        }
        return db.changes();
    }

    std::expected<int, Error> rekey_debug_override_pid(
        Database& db, std::string_view session_id, std::optional<std::int64_t> old_pid, std::optional<std::int64_t> new_pid)
    {
        if (session_id.empty() || !old_pid || !new_pid || *old_pid == *new_pid)
        {
            return 0;
        }
        const std::string prefix = std::string(kDebugOverrideMetaPrefix) + std::string(session_id) + ".";
        auto rows = list_meta_prefix(db, prefix);
        if (!rows)
        {
            return std::unexpected(rows.error());
        }
        int rekeyed = 0;
        for (const auto& [key, value] : *rows)
        {
            const std::string_view override_key = std::string_view(key).substr(prefix.size());
            if (override_key.empty() || override_key.find('.') != std::string_view::npos)
            {
                continue; // another session's id that merely starts with this one plus '.', or not a key at all
            }
            auto parsed = nlohmann::json::parse(value, nullptr, /*allow_exceptions=*/false);
            if (parsed.is_discarded() || !parsed.is_object() || !parsed.contains("os_pid") || !parsed.at("os_pid").is_number_integer() ||
                parsed.at("os_pid").get<std::int64_t>() != *old_pid)
            {
                continue;
            }
            parsed["os_pid"] = *new_pid;
            if (auto written = set_meta(db, key, parsed.dump()); !written)
            {
                return std::unexpected(written.error());
            }
            ++rekeyed;
        }
        return rekeyed;
    }
} // namespace kaarne::Storage
