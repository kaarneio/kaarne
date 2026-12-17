// SPDX-License-Identifier: AGPL-3.0-or-later
// See WorkChangeCounter.hpp for the contract.

#include "kaarne/Storage/WorkChangeCounter.hpp"

#include "kaarne/Storage/Database.hpp"
#include "kaarne/Storage/Schema.hpp"
#include "kaarne/Storage/Statement.hpp"

#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <random>

namespace kaarne::Storage
{
    namespace
    {
        constexpr std::array<std::string_view, 3> kTriggerOps = {"INSERT", "UPDATE", "DELETE"};

        // The Postgres trigger function: one UPDATE per writing STATEMENT (a statement that touched no row still
        // moves it -- one lost 304, never a stale one). Single-quoted body: Pg::render never rewrites a literal.
        std::string pg_bump_function_ddl(std::string_view meta)
        {
            return "CREATE OR REPLACE FUNCTION kaarne_work_change_bump() RETURNS trigger LANGUAGE plpgsql AS '"
                   "BEGIN "
                   "UPDATE \"" +
                   std::string(meta) +
                   "\" SET value = CAST(CAST(value AS BIGINT) + 1 AS TEXT) WHERE key = ''work_change_counter''; "
                   "RETURN NULL; "
                   "END'";
        }

        // The table the counter row lives in: kMetaTable, the version ledger's table (Schema.hpp meta_table). No meta
        // table at all is an error here (nothing to install the counter into).
        std::expected<std::string, Error> counter_table(Database& db)
        {
            auto table = meta_table(db);
            if (!table)
            {
                return std::unexpected(table.error());
            }
            if (!*table)
            {
                return std::unexpected(Error{.code = 0, .message = "work change counter: no meta table (" + std::string(kMetaTable) + ") in this database"});
            }
            return std::string(**table);
        }

        std::string quote_name(std::string_view table)
        {
            return "\"" + std::string(table) + "\"";
        }

        // A start far from 0/1 and different on every seed: [2^40, 2^62).
        std::string random_seed()
        {
            std::random_device device;
            std::uint64_t value = (static_cast<std::uint64_t>(device()) << 32) ^ device();
            value ^= static_cast<std::uint64_t>(std::chrono::system_clock::now().time_since_epoch().count());
            value &= (std::uint64_t{1} << 62) - 1;
            value |= std::uint64_t{1} << 40;
            return std::to_string(value);
        }
    } // namespace

    std::string work_change_trigger_name(std::string_view table, std::string_view op)
    {
        std::string name = "kaarne_wcc_";
        name += table;
        name += op == "INSERT" ? "_ins" : op == "UPDATE" ? "_upd" : "_del";
        return name;
    }

    std::expected<void, Error> install_work_change_counter(Database& db)
    {
        auto meta = counter_table(db);
        if (!meta)
        {
            return std::unexpected(meta.error());
        }
        {
            auto seed = Statement::create(db, "INSERT INTO " + quote_name(*meta) + " (key, value) VALUES (?1, ?2) ON CONFLICT(key) DO NOTHING");
            if (!seed)
            {
                return std::unexpected(seed.error());
            }
            if (auto r = seed->bind(1, kWorkChangeCounterKey); !r)
            {
                return r;
            }
            if (auto r = seed->bind(2, random_seed()); !r)
            {
                return r;
            }
            if (auto r = seed->step(); !r)
            {
                return std::unexpected(r.error());
            }
        }
        return install_work_change_triggers(db);
    }

    std::expected<void, Error> install_work_change_triggers(Database& db)
    {
        const bool postgres = db.dialect() == Dialect::Postgres;
        auto meta = counter_table(db);
        if (!meta)
        {
            return std::unexpected(meta.error());
        }
        if (postgres)
        {
            if (auto r = db.execute(pg_bump_function_ddl(*meta)); !r)
            {
                return r;
            }
        }
        for (const std::string_view table : kWorkChangeCounterTables)
        {
            // Every counted table exists at this step's version; a hand-built test fixture walking the ladder may
            // lack one, and a table that is not there has no write to count.
            auto exists = db.table_exists(table);
            if (!exists)
            {
                return std::unexpected(exists.error());
            }
            if (!*exists)
            {
                continue;
            }
            for (const std::string_view op : kTriggerOps)
            {
                const std::string name = work_change_trigger_name(table, op);
                const std::string sql =
                    postgres ? "CREATE OR REPLACE TRIGGER " + name + " AFTER " + std::string(op) + " ON " + quote_name(table) +
                                   " FOR EACH STATEMENT EXECUTE FUNCTION kaarne_work_change_bump()"
                             : "CREATE TRIGGER IF NOT EXISTS " + name + " AFTER " + std::string(op) + " ON " + quote_name(table) +
                                   " BEGIN UPDATE " + quote_name(*meta) + " SET value = CAST(CAST(value AS INTEGER) + 1 AS TEXT) WHERE key = '" +
                                   std::string(kWorkChangeCounterKey) + "'; END;";
                if (auto r = db.execute(sql); !r)
                {
                    return r;
                }
            }
        }
        return {};
    }

    std::expected<void, Error> drop_work_change_triggers(Database& db)
    {
        const bool postgres = db.dialect() == Dialect::Postgres;
        for (const std::string_view table : kWorkChangeCounterTables)
        {
            for (const std::string_view op : kTriggerOps)
            {
                const std::string name = work_change_trigger_name(table, op);
                if (auto r = db.execute(postgres ? "DROP TRIGGER IF EXISTS " + name + " ON " + quote_name(table) : "DROP TRIGGER IF EXISTS " + name + ";"); !r)
                {
                    return r;
                }
            }
        }
        return {};
    }

    std::expected<std::optional<std::string>, Error> read_work_change_counter(Database& db)
    {
        if (db.dialect() != Dialect::Sqlite)
        {
            return std::optional<std::string>{};
        }
        // The poll path: one keyed read of kMetaTable, no catalog lookup.
        auto stmt = Statement::create(db, "SELECT value FROM " + quote_name(kMetaTable) + " WHERE key = ?");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = stmt->bind(1, kWorkChangeCounterKey); !r)
        {
            return std::unexpected(r.error());
        }
        auto row = stmt->step();
        if (!row)
        {
            return std::unexpected(row.error());
        }
        if (!*row || stmt->column_is_null(0))
        {
            return std::optional<std::string>{};
        }
        std::string value = stmt->column_text(0);
        if (value.empty())
        {
            return std::optional<std::string>{};
        }
        return std::optional<std::string>{std::move(value)};
    }

    const std::string& work_change_process_nonce()
    {
        static const std::string nonce = [] {
            std::random_device device;
            std::string out;
            for (int i = 0; i < 4; ++i)
            {
                char buffer[9];
                std::snprintf(buffer, sizeof buffer, "%08x", static_cast<unsigned>(device()));
                out += buffer;
            }
            return out + "-" + std::to_string(std::chrono::system_clock::now().time_since_epoch().count());
        }();
        return nonce;
    }
} // namespace kaarne::Storage
