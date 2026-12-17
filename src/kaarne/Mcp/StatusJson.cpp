// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Mcp/StatusJson.hpp"

#include "kaarne/Utf8Path.hpp"

#include <filesystem>
#include <system_error>

namespace kaarne::Mcp
{
    namespace
    {
        template <typename T>
        [[nodiscard]] nlohmann::json value_or_null(const std::optional<T>& value)
        {
            return value ? nlohmann::json(*value) : nlohmann::json(nullptr);
        }

        // blks_hit / (blks_hit + blks_read): the shared-buffer hit ratio. null when either
        // counter is unread, or when both are 0 (no block was asked for yet: no ratio exists).
        [[nodiscard]] nlohmann::json cache_hit_ratio(const Storage::PostgresStatus& pg)
        {
            if (!pg.blks_hit || !pg.blks_read)
            {
                return nullptr;
            }
            const auto hit = *pg.blks_hit;
            const auto total = hit + *pg.blks_read;
            if (total <= 0)
            {
                return nullptr;
            }
            return static_cast<double>(hit) / static_cast<double>(total);
        }
    } // namespace

    nlohmann::json status_storage_json(const Storage::DatabaseStatus& status, const std::optional<std::string>& target, bool is_admin)
    {
        nlohmann::json storage{
            {"backend", std::string(Storage::dialect_name(status.backend))},
            {"engineVersion", value_or_null(status.server_version)},
            {"latencyMs", status.latency_ms},
        };
        if (status.backend != Storage::Dialect::Sqlite && is_admin)
        {
            storage["target"] = target && !target->empty() ? nlohmann::json(*target) : nlohmann::json(nullptr);
        }
        return storage;
    }

    nlohmann::json status_data_root_json(const Storage::DatabaseStatus& status, const std::string& database_path,
                                         const DataRootResolution& resolved, bool is_admin)
    {
        if (status.backend != Storage::Dialect::Sqlite)
        {
            return is_admin ? nlohmann::json{{"path", resolved.dir}, {"source", resolved.source}} : nlohmann::json(nullptr);
        }
        std::error_code ec;
        const std::filesystem::path file = path_from_utf8(database_path);
        std::filesystem::path absolute = std::filesystem::absolute(file, ec);
        if (ec)
        {
            absolute = file;
        }
        const std::string dir = utf8_string(absolute.lexically_normal().parent_path());
        return nlohmann::json{{"path", dir}, {"source", dir == resolved.dir ? resolved.source : std::string("override")}};
    }

    nlohmann::json status_database_json(const Storage::DatabaseStatus& status, const std::string& database_path)
    {
        switch (status.backend)
        {
        case Storage::Dialect::Sqlite:
        {
            // The legacy four keys, exactly as /api/status always served them.
            const auto& sqlite = status.sqlite;
            return nlohmann::json{
                {"path", database_path},
                {"sizeBytes", status.size_bytes},
                {"pageCount", sqlite ? nlohmann::json(sqlite->page_count) : nlohmann::json(nullptr)},
                {"journalMode", sqlite ? nlohmann::json(sqlite->journal_mode) : nlohmann::json(nullptr)},
            };
        }
        case Storage::Dialect::Postgres:
        {
            if (!status.postgres)
            {
                // database_status never answers this way (it refuses facts that do not match the
                // dialect); a hand-built status still gets the honest key set, every fact unread.
                return nlohmann::json{
                    {"sizeBytes", status.size_bytes},  {"schema", nullptr},          {"serverVersionNum", nullptr},
                    {"blockSize", nullptr},            {"databaseSizeBytes", nullptr}, {"walLevel", nullptr},
                    {"synchronousCommit", nullptr},    {"inRecovery", nullptr},      {"maxConnections", nullptr},
                    {"numBackends", nullptr},          {"cacheHitRatio", nullptr},   {"xactCommit", nullptr},
                    {"xactRollback", nullptr},         {"deadlocks", nullptr},       {"statsReset", nullptr},
                };
            }
            const auto& pg = *status.postgres;
            return nlohmann::json{
                {"sizeBytes", status.size_bytes},
                {"schema", pg.schema},
                {"serverVersionNum", pg.server_version_num},
                {"blockSize", pg.block_size},
                {"databaseSizeBytes", value_or_null(pg.database_size_bytes)},
                {"walLevel", value_or_null(pg.wal_level)},
                {"synchronousCommit", value_or_null(pg.synchronous_commit)},
                {"inRecovery", value_or_null(pg.in_recovery)},
                {"maxConnections", value_or_null(pg.max_connections)},
                {"numBackends", value_or_null(pg.num_backends)},
                {"cacheHitRatio", cache_hit_ratio(pg)},
                {"xactCommit", value_or_null(pg.xact_commit)},
                {"xactRollback", value_or_null(pg.xact_rollback)},
                {"deadlocks", value_or_null(pg.deadlocks)},
                {"statsReset", value_or_null(pg.stats_reset)},
            };
        }
        }
        // A backend this build does not know: the neutral size only.
        return nlohmann::json{{"sizeBytes", status.size_bytes}};
    }
} // namespace kaarne::Mcp
