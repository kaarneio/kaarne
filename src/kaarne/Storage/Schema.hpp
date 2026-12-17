// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

#include "kaarne/Error.hpp"
#include "kaarne/Storage/Database.hpp"

#include <expected>
#include <functional>
#include <optional>
#include <span>
#include <string_view>

namespace kaarne::Storage
{
    // Current schema version this build of Kaarne expects. Bump this whenever
    // Schema.cpp's DDL changes in a way an existing database needs to
    // migrate for, and add the corresponding step to kMigrations in
    // Schema.cpp (kept next to kSchemaDdl, not exposed here).
    inline constexpr int kSchemaVersion = 148; // The latest step of kMigrations in Schema.cpp; the comment on each step there records what it changed.
    // v125's Postgres half, here so the render test pins the
    // text the step really runs. The name is the one Postgres gives the inline
    // column CHECK of kSchemaDdl.
    inline constexpr const char* kAgentSessionStatusWidenPgDdl =
        "ALTER TABLE agent_session DROP CONSTRAINT IF EXISTS agent_session_status_check; "
        "ALTER TABLE agent_session ADD CONSTRAINT agent_session_status_check "
        "CHECK (status IN ('running', 'exited', 'killed', 'sleeping'));";

    // v134's Postgres half: task.status gains
    // 'deferred'. The name is the one Postgres gives the inline column CHECK.
    inline constexpr const char* kTaskStatusWidenPgDdl =
        "ALTER TABLE task DROP CONSTRAINT IF EXISTS task_status_check; "
        "ALTER TABLE task ADD CONSTRAINT task_status_check "
        "CHECK (status IN ('pending','in_progress','blocked','done','cancelled','deferred'));";

    // One version-to-version step: `to_version` is the schema_version the
    // database is at once `apply` succeeds against it. Each step runs
    // inside its own transaction (see apply_migrations) — a failing step
    // leaves the database at its prior version, not partially migrated.
    struct SchemaMigration
    {
        int to_version;
        std::function<std::expected<void, Error>(Database&)> apply;
    };

    // Walks `migrations` (must be sorted ascending by to_version) forward
    // from `from_version`: any step whose to_version is already <=
    // from_version is skipped (already applied), everything after that is
    // applied and recorded in order. Stops at the first failing step and
    // returns its error without recording that step's version — an earlier
    // step that already committed stays committed (each step is its own
    // transaction, not one transaction for the whole walk), so a database
    // that fails migrating from 3 to 5 partway through is left at 4, not 3
    // or 5, and re-running ensure_schema later resumes from there.
    //
    // Exposed publicly (rather than kept file-local in Schema.cpp) so the
    // migration-walking mechanism itself can be tested in isolation with a
    // synthetic migration list, independent of whatever real migrations
    // exist at any given time.
    [[nodiscard]] std::expected<void, Error> apply_migrations(
        Database& db, int from_version, std::span<const SchemaMigration> migrations);

    // The instance key/value table, the version ledger's home. It is the only
    // name this build reads: a database whose
    // catalog holds tables but no kaarne_meta was not created by this build and
    // ensure_schema refuses it before anything is written.
    inline constexpr std::string_view kMetaTable = "kaarne_meta";
    // ensure_schema's foreign-catalog probe on Postgres (any base table in
    // current_schema(), the filter of PgSchema's sqlite_master view, read from
    // pg_class because that view does not exist yet on a schema this build never
    // touched); here so the render test pins that it passes through unchanged.
    inline constexpr const char* kForeignCatalogProbePgSql =
        "SELECT 1 FROM pg_class c JOIN pg_namespace n ON n.oid = c.relnamespace "
        "WHERE n.nspname = current_schema() AND c.relkind IN ('r', 'p') LIMIT 1";

    // The v148 step's table (the kept-row record; see kFileKeptStep in Schema.cpp): ONE string run by
    // both fresh-create and the step; here so the render test pins its Postgres form.
    inline constexpr std::string_view kFileKeptDdl = R"sql(
            CREATE TABLE IF NOT EXISTS file_kept (
                file_id INTEGER PRIMARY KEY REFERENCES file(file_id) ON DELETE CASCADE,
                kept_at TEXT NOT NULL
            ) STRICT;
        )sql";

    // Which table holds the version ledger on this database: kMetaTable when it
    // exists as a base table (a view of that name does not count), nullopt when
    // it does not, so there is no Kaarne schema here.
    [[nodiscard]] std::expected<std::optional<std::string_view>, Error> meta_table(Database& db);

    // Reads the schema_version this database currently has recorded, or 0
    // for a fresh database with no meta table yet.
    [[nodiscard]] std::expected<int, Error> schema_version(Database& db);

    // Idempotent and safe to call on every startup. Sets Kaarne's required
    // PRAGMAs unconditionally (session-scoped, not persisted — every
    // connection needs to set them again), then either creates a fresh
    // database at kSchemaVersion directly (nothing to migrate FROM), walks
    // an existing older database forward via apply_migrations, or no-ops if
    // it's already current.
    [[nodiscard]] std::expected<void, Error> ensure_schema(Database& db);
} // namespace kaarne::Storage
