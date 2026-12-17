// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// EVERY TABLE OUT AS JSON LINES, AND BACK IN -- the backend-neutral copy and
// the SQLite->Postgres migration path.
//
// The memory export (MemoryStore export_memories / import_memories) generalised
// to every table, written once against the Database/Statement facade so the same
// code reads and writes SQLite and Postgres. The only backend-specific SQL is the
// small catalog section in StorageExport.cpp (SQLite typeof() and
// defer_foreign_keys; Postgres foreign-key drop/re-add and identity reseed); the
// table and column lists come from the SQLite catalog shapes Kaarne already gives
// every Postgres schema (PgSchema.hpp kCompatibilityDdl: a sqlite_master view and
// a pragma_table_info() that lists exactly the LOGICAL columns -- no generated
// `seq`, no ALWAYS identity).
//
// LAYOUT. A path ending in ".jsonl" is ONE file, anything else a DIRECTORY:
//   <dir>/manifest.json             written LAST: a directory without it is an
//                                   incomplete export and is refused
//   <dir>/tables/<table>.jsonl      one JSON object per row, keyed by column
//   <dir>/search/<corpus>.jsonl     one JSON object per search document
//   <file>.jsonl                    {"table":t,"row":{...}} and
//                                   {"search":c,"doc":{...}} lines, then ONE
//                                   {"manifest":{...}} line, last (the same
//                                   completeness marker)
// The manifest: format "kaarne-storage-export" (the only format the importer reads), format_version, schema_version,
// backend (the SOURCE's), created_at (UTC), tables[{name, rows, columns}] in
// load order (foreign-key parents first), search[{corpus, documents, fields}],
// skipped[] (the engine-owned tables not copied, named for the record).
//
// VALUES. NULL -> null, an integer -> a JSON integer, a real -> a JSON number
// ({"$real":"inf"|"-inf"|"nan"} when not finite), text -> a JSON string
// ({"$text":<base64>} when it is not valid UTF-8, so SQLite's byte-exact text
// survives), a blob -> {"$blob":<base64>} (byte-identical). On SQLite the kind
// is the VALUE's storage class (typeof), on Postgres the column's declared type.
//
// ROW ORDER. Rows leave in insertion order (rowid on SQLite, the identity `seq`
// on Postgres; a table without one -- SQLite WITHOUT ROWID -- by primary key)
// and are inserted in that order, so every `ORDER BY {SEQ}` read and every
// rowid-ordered tie answers the same on the target.
//
// SEARCH. The search ENGINE's tables (FTS5 and its shadow tables, Postgres'
// tsvector tables -- SearchIndex::is_engine_table) are never copied. The export
// carries each corpus's DOCUMENTS (SearchIndex::for_each_document, insertion
// order) and the import re-feeds them through SearchIndex::index_*, so the
// TARGET engine builds its own index -- same documents, same order, same hits.
//
// IMPORT (one transaction; a refusal or failure leaves the target's rows as
// they were):
//   1. the manifest must be complete and its schema_version == kSchemaVersion
//      of THIS binary (older and newer are refused by name -- before the target
//      is touched at all);
//   2. the target: no Kaarne schema yet -> created (ensure_schema); a Kaarne
//      schema must be at kSchemaVersion and EMPTY -- every table holding exactly
//      what a fresh ensure_schema holds (its seed rows) -- unless
//      ImportOptions::replace, which deletes every row first. The safe default
//      is refuse;
//   3. the target's tables and columns must be the manifest's;
//   4. every table is emptied, the rows are loaded in manifest order (foreign
//      keys: Postgres drops them for the load and re-adds every one after it,
//      which re-validates all rows -- a cycle such as question <->
//      question_proposal and self references load in any order; SQLite defers
//      them to COMMIT, plus a foreign_key_check), identity sequences are moved
//      past the loaded ids (reseed_identity), the search corpora are rebuilt;
//   5. every table's COUNT(*) and every corpus's document count must equal the
//      manifest, or the transaction rolls back with the mismatch named.
// Stop the daemon that uses the target first: the import holds the write
// transaction for its whole run.

#include "kaarne/Error.hpp"
#include "kaarne/Storage/Database.hpp"

#include <cstdint>
#include <expected>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace kaarne::Storage
{
    // The exporter writes kExportFormat.
    // it is also the only format the importer reads; a manifest that names any other is refused.
    inline constexpr std::string_view kExportFormat = "kaarne-storage-export";
    inline constexpr int kExportFormatVersion = 1;

    // Error.code of the export/import refusals (not engine failures; far above
    // any SQLite result code).
    inline constexpr int kExportInvalid = 9100;               // an unreadable / incomplete / foreign export, or a bad destination
    inline constexpr int kImportSchemaVersionMismatch = 9101; // export or target schema version != this binary's
    inline constexpr int kImportTargetNotEmpty = 9102;        // the target holds data and replace was not asked for
    inline constexpr int kImportCountMismatch = 9103;         // a table's / corpus's row count differs from the manifest
    inline constexpr int kImportSchemaMismatch = 9104;        // the target's tables or columns differ from the export's

    struct ExportTable
    {
        std::string name;
        std::int64_t rows = 0;
        std::vector<std::string> columns;
    };

    struct ExportCorpus
    {
        std::string corpus; // search_corpus_name
        std::int64_t documents = 0;
        std::vector<std::string> fields;
    };

    struct ExportManifest
    {
        std::string format{kExportFormat};
        int format_version = kExportFormatVersion;
        int schema_version = 0;
        std::string backend;    // the source's dialect: "sqlite" | "postgres"
        std::string created_at; // UTC "YYYY-MM-DDTHH:MM:SSZ"
        std::vector<ExportTable> tables; // load order
        std::vector<ExportCorpus> search;
        std::vector<std::string> skipped; // engine-owned tables, not copied

        [[nodiscard]] std::int64_t total_rows() const;
        [[nodiscard]] std::int64_t total_documents() const;
    };

    // True when `path` names the single-file layout (extension ".jsonl").
    [[nodiscard]] bool export_is_single_file(const std::filesystem::path& path);

    // Writes `db` to `destination` (see LAYOUT). The destination must not exist,
    // or be an empty directory (directory layout only) -- an export never
    // overwrites anything. Reads inside one snapshot (a read transaction;
    // REPEATABLE READ on Postgres).
    [[nodiscard]] std::expected<ExportManifest, Error> export_database(Database& db, const std::filesystem::path& destination);

    // The manifest of the export at `source` (directory or .jsonl file),
    // validated: format, format_version, every section well formed.
    [[nodiscard]] std::expected<ExportManifest, Error> read_export_manifest(const std::filesystem::path& source);

    // kImportSchemaVersionMismatch unless manifest.schema_version == kSchemaVersion,
    // with a message naming both versions and what to do.
    [[nodiscard]] std::expected<void, Error> check_export_schema_version(const ExportManifest& manifest);

    struct ImportOptions
    {
        bool replace = false; // delete every row of a non-empty target first
    };

    struct ImportResult
    {
        ExportManifest manifest;     // as read (its counts are what the target now holds, verified)
        bool created_schema = false; // the target had no Kaarne schema
        bool replaced = false;       // the target held data and replace deleted it
    };

    [[nodiscard]] std::expected<ImportResult, Error> import_database(Database& db, const std::filesystem::path& source,
                                                                    const ImportOptions& options = {});

    // The manifest as JSON text (the manifest.json shape), for `--json` output.
    [[nodiscard]] std::string export_manifest_json(const ExportManifest& manifest, int indent = 2);
} // namespace kaarne::Storage
