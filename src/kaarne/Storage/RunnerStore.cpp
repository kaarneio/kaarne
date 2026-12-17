// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Storage/RunnerStore.hpp"

#include "kaarne/Hash.hpp"
#include "kaarne/Storage/Statement.hpp"

#include <array>
#include <iomanip>
#include <random>
#include <sstream>

namespace kaarne::Storage
{
    namespace
    {
        // Same shape and same reasoning as PrincipalStore.cpp's own
        // generate_token (32 bytes of std::random_device entropy, hex-
        // encoded, called repeatedly as an entropy SOURCE rather than a
        // PRNG seed) -- duplicated rather than shared, matching this
        // codebase's own per-store id/token generator convention (see
        // EndpointStore's generate_endpoint_id, JournalStore's
        // generate_journal_id: each store owns its own tiny generator
        // rather than reaching for one shared utility).
        [[nodiscard]] std::string generate_runner_token()
        {
            std::random_device rd;
            std::array<unsigned char, 32> bytes{};
            for (auto& byte : bytes)
            {
                byte = static_cast<unsigned char>(rd() & 0xFFu);
            }
            std::ostringstream hex;
            hex << std::hex << std::setfill('0');
            for (const auto byte : bytes)
            {
                hex << std::setw(2) << static_cast<unsigned int>(byte);
            }
            return hex.str();
        }

        [[nodiscard]] std::expected<std::string, Error> generate_runner_id(Database& db)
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

        constexpr std::string_view kRunnerColumns =
            "runner_id, label, kind, COALESCE(machine_fingerprint, ''), author_id, "
            "COALESCE(last_seen_at, ''), COALESCE(registered_at, ''), COALESCE(revoked_at, ''), "
            "model_host, COALESCE(model_host_status, ''), COALESCE(model_host_status_at, '')";

        [[nodiscard]] RunnerRow read_runner_row(Statement& stmt)
        {
            RunnerRow row;
            row.runner_id = stmt.column_text(0);
            row.label = stmt.column_text(1);
            row.kind = stmt.column_text(2);
            row.machine_fingerprint = stmt.column_text(3);
            if (!stmt.column_is_null(4))
            {
                row.author_id = stmt.column_int64(4);
            }
            row.last_seen_at = stmt.column_text(5);
            row.registered_at = stmt.column_text(6);
            row.revoked_at = stmt.column_text(7);
            row.model_host = stmt.column_int64(8) != 0;
            row.model_host_status = stmt.column_text(9);
            row.model_host_status_at = stmt.column_text(10);
            return row;
        }

        [[nodiscard]] std::expected<void, Error> bind_int_or_null(Statement& stmt, int index, const std::optional<std::int64_t>& value)
        {
            if (!value)
            {
                return stmt.bind_null(index);
            }
            return stmt.bind(index, *value);
        }
    } // namespace

    std::expected<MintedRunner, Error> create_runner(
        Database& db, std::string_view label, const RunnerProvenance& provenance, bool model_host)
    {
        if (label.empty())
        {
            return std::unexpected(Error{.code = 0, .message = "a runner needs a label"});
        }

        auto runner_id = generate_runner_id(db);
        if (!runner_id)
        {
            return std::unexpected(runner_id.error());
        }
        const std::string token = generate_runner_token();
        const std::string token_hash = sha256_hex(token);

        auto insert = Statement::create(
            db,
            "INSERT INTO runner (runner_id, label, kind, token_sha256, author_id, registered_at, model_host) "
            "VALUES (?, ?, 'client', ?, ?, {NOW}, ?)");
        if (!insert)
        {
            return std::unexpected(insert.error());
        }
        if (auto r = insert->bind(1, *runner_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = insert->bind(2, label); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = insert->bind(3, token_hash); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = bind_int_or_null(*insert, 4, provenance.author_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = insert->bind(5, static_cast<std::int64_t>(model_host ? 1 : 0)); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = insert->step(); !r)
        {
            return std::unexpected(r.error());
        }

        return MintedRunner{.runner_id = *runner_id, .token = token};
    }

    std::expected<std::string, Error> ensure_server_runner(Database& db)
    {
        auto existing = Statement::create(db, "SELECT runner_id FROM runner WHERE kind = 'server'");
        if (!existing)
        {
            return std::unexpected(existing.error());
        }
        auto row = existing->step();
        if (!row)
        {
            return std::unexpected(row.error());
        }
        if (*row)
        {
            return existing->column_text(0);
        }

        auto runner_id = generate_runner_id(db);
        if (!runner_id)
        {
            return std::unexpected(runner_id.error());
        }
        auto insert = Statement::create(
            db, "INSERT INTO runner (runner_id, label, kind, registered_at) VALUES (?, 'Server', 'server', {NOW})");
        if (!insert)
        {
            return std::unexpected(insert.error());
        }
        if (auto r = insert->bind(1, *runner_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = insert->step(); !r)
        {
            return std::unexpected(r.error());
        }
        return *runner_id;
    }

    std::expected<std::vector<RunnerRow>, Error> list_runners(Database& db)
    {
        const std::string sql =
            "SELECT " + std::string(kRunnerColumns) + " FROM runner ORDER BY (kind != 'server'), label";
        auto stmt = Statement::create(db, sql);
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        std::vector<RunnerRow> out;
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
            out.push_back(read_runner_row(*stmt));
        }
        return out;
    }

    std::expected<std::optional<RunnerRow>, Error> authenticate_runner_token(Database& db, std::string_view raw_token)
    {
        const std::string token_hash = sha256_hex(raw_token);
        const std::string sql =
            "SELECT " + std::string(kRunnerColumns) + " FROM runner WHERE token_sha256 = ? AND revoked_at IS NULL";
        auto stmt = Statement::create(db, sql);
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = stmt->bind(1, token_hash); !r)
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
            return std::nullopt;
        }
        return read_runner_row(*stmt);
    }

    std::expected<bool, Error> revoke_runner(Database& db, std::string_view runner_id)
    {
        auto exists = Statement::create(db, "SELECT 1 FROM runner WHERE runner_id = ?");
        if (!exists)
        {
            return std::unexpected(exists.error());
        }
        if (auto r = exists->bind(1, runner_id); !r)
        {
            return std::unexpected(r.error());
        }
        auto exists_row = exists->step();
        if (!exists_row)
        {
            return std::unexpected(exists_row.error());
        }
        if (!*exists_row)
        {
            return false;
        }

        auto update = Statement::create(db, "UPDATE runner SET revoked_at = {NOW} WHERE runner_id = ?");
        if (!update)
        {
            return std::unexpected(update.error());
        }
        if (auto r = update->bind(1, runner_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = update->step(); !r)
        {
            return std::unexpected(r.error());
        }
        return true;
    }

    std::expected<bool, Error> touch_runner_heartbeat(Database& db, std::string_view runner_id, std::string_view machine_fingerprint)
    {
        auto exists = Statement::create(db, "SELECT 1 FROM runner WHERE runner_id = ?");
        if (!exists)
        {
            return std::unexpected(exists.error());
        }
        if (auto r = exists->bind(1, runner_id); !r)
        {
            return std::unexpected(r.error());
        }
        auto exists_row = exists->step();
        if (!exists_row)
        {
            return std::unexpected(exists_row.error());
        }
        if (!*exists_row)
        {
            return false;
        }

        const bool has_fingerprint = !machine_fingerprint.empty();
        const std::string sql = has_fingerprint
            ? "UPDATE runner SET last_seen_at = {NOW}, machine_fingerprint = ? WHERE runner_id = ?"
            : "UPDATE runner SET last_seen_at = {NOW} WHERE runner_id = ?";
        auto update = Statement::create(db, sql);
        if (!update)
        {
            return std::unexpected(update.error());
        }
        int index = 1;
        if (has_fingerprint)
        {
            if (auto r = update->bind(index++, machine_fingerprint); !r)
            {
                return std::unexpected(r.error());
            }
        }
        if (auto r = update->bind(index++, runner_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = update->step(); !r)
        {
            return std::unexpected(r.error());
        }
        return true;
    }

    std::expected<std::optional<RunnerRow>, Error> find_runner(Database& db, std::string_view runner_id)
    {
        const std::string sql = "SELECT " + std::string(kRunnerColumns) + " FROM runner WHERE runner_id = ?";
        auto stmt = Statement::create(db, sql);
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = stmt->bind(1, runner_id); !r)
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
            return std::nullopt;
        }
        return read_runner_row(*stmt);
    }

    std::expected<bool, Error> is_runner_stale(Database& db, std::string_view runner_id, std::int64_t stale_after_seconds)
    {
        auto stmt = Statement::create(
            db,
            "SELECT revoked_at IS NOT NULL OR last_seen_at IS NULL "
            "OR (julianday('now') - julianday(last_seen_at)) * 86400.0 > ? "
            "FROM runner WHERE runner_id = ?");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = stmt->bind(1, stale_after_seconds); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = stmt->bind(2, runner_id); !r)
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
            // No such runner at all -- can't confirm alive, so honest
            // means stale, not a silent false.
            return true;
        }
        return stmt->column_int64(0) != 0;
    }

    std::expected<bool, Error> record_model_host_status(Database& db, std::string_view runner_id, std::string_view status_json)
    {
        if (status_json.empty())
        {
            return std::unexpected(Error{.code = 0, .message = "a model-host status report needs a body"});
        }
        // RETURNING tells whether the guarded UPDATE matched a row without a
        // second read (an active model-host row with this exact id).
        auto update = Statement::create(db,
            "UPDATE runner SET model_host_status = ?, model_host_status_at = {NOW} "
            "WHERE runner_id = ? AND model_host = 1 AND kind = 'client' AND revoked_at IS NULL RETURNING runner_id");
        if (!update)
        {
            return std::unexpected(update.error());
        }
        if (auto r = update->bind(1, status_json); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = update->bind(2, runner_id); !r)
        {
            return std::unexpected(r.error());
        }
        auto row = update->step();
        if (!row)
        {
            return std::unexpected(row.error());
        }
        const bool matched = *row;
        if (matched)
        {
            // Drain to completion so the UPDATE is fully applied before the
            // statement is finalized.
            auto rest = update->step();
            if (!rest)
            {
                return std::unexpected(rest.error());
            }
        }
        return matched;
    }
} // namespace kaarne::Storage
