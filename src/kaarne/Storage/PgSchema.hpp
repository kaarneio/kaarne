// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// ONE SQL SOURCE, RENDERED FOR POSTGRES.
//
// Kaarne's stores and Schema.cpp carry exactly one SQL text per statement,
// written in the SQLite dialect (plus the SqlTokens.hpp tokens). There is no
// second, hand-written Postgres schema: a Postgres driver passes every text it
// is given through render() below, a pure, scanner-based rewrite (string
// literals, quoted identifiers and comments are never touched). On SQLite
// nothing here runs at all, so the SQLite SQL stays byte-identical. This
// file depends neither on libpq (runtime-loaded by PgDriver.cpp)
// nor on how a run selects its backend.
//
// What render() does, statement by statement:
//   any statement   ?, ?N -> $N (SQLite's numbering rule); a bare `?N IS
//                   [NOT] NULL` operand -> its own probe $M (null_probes);
//                   INSERT OR IGNORE
//                   -> INSERT ... ON CONFLICT DO NOTHING; a IS [NOT] b ->
//                   IS [NOT] DISTINCT FROM (b not NULL/TRUE/FALSE); == -> =;
//                   LIKE -> ILIKE ESCAPE '' (SQLite LIKE is ASCII case-
//                   insensitive and has no escape character); a GLOB b ->
//                   a ~ kaarne_glob(b); type words INTEGER/INT/REAL/BLOB ->
//                   BIGINT/BIGINT/DOUBLE PRECISION/BYTEA; `x` / [x] -> "x";
//                   datetime/date/time/strftime/julianday/unixepoch ->
//                   to_char/EXTRACT over a UTC timestamp; lower(hex(
//                   randomblob(16))) -> a 32-hex uuid; instr -> strpos;
//                   ifnull -> coalesce; group_concat -> string_agg; scalar
//                   max/min(a, b, ...) -> GREATEST/LEAST; last_insert_rowid()
//                   -> lastval(); every ORDER BY item without NULLS gets
//                   SQLite's NULL placement (NULLS FIRST asc, NULLS LAST desc).
//   CREATE TABLE    an `INTEGER PRIMARY KEY` rowid alias -> BIGINT GENERATED
//                   BY DEFAULT AS IDENTITY; AUTOINCREMENT, STRICT, WITHOUT
//                   ROWID dropped; every REFERENCES / FOREIGN KEY is lifted
//                   out into a ForeignKey the driver adds (ALTER TABLE ... ADD)
//                   once the referenced table exists -- SQLite accepts a
//                   forward or circular reference, Postgres does not (5 in
//                   the fresh create); a rowid table gets a
//                   `seq` column ({SEQ} is rowid on SQLite, seq on Postgres:
//                   GENERATED ALWAYS AS (<alias>) STORED when the table has a
//                   rowid alias, else GENERATED ALWAYS AS IDENTITY).
//   CREATE VIRTUAL TABLE -> refused by name: the search tables are the
//                   search engine's own (SearchIndex::create_tables;
//                   PgSearchIndex on Postgres).
//   CREATE VIEW IF NOT EXISTS -> CREATE OR REPLACE VIEW.
//   PRAGMA, INSERT OR REPLACE / REPLACE INTO -> refused by name (an error,
//                   never a silent no-op).
//
// kCompatibilityDdl (Postgres-native, never rendered) gives each Kaarne
// schema the three SQLite catalog shapes the stores read: kaarne_glob(text),
// a sqlite_master view and pragma_table_info(text).

#include <cstddef>
#include <cstdint>
#include <expected>
#include <string>
#include <string_view>
#include <vector>

namespace kaarne::Storage::Pg
{
    // A Postgres database starts from a
    // baseline at the shipping schema version; no SQLite migration step at or
    // below it ever runs on Postgres (they are SQLite-only history). A
    // Postgres database stamped 0 < v < this version cannot have been made by
    // Kaarne and is refused by name. Schema.cpp static_asserts it is <=
    // kSchemaVersion; later steps are written dual-dialect.
    inline constexpr int kPostgresBaselineVersion = 120;

    // A foreign key lifted out of a CREATE TABLE.
    struct ForeignKey
    {
        std::string table;            // the referencing table
        std::string referenced_table; // must exist before `clause` can be added
        std::string clause;           // "FOREIGN KEY (c) REFERENCES t (k) ON DELETE CASCADE"
    };

    struct RenderedSql
    {
        std::vector<std::string> statements;  // Postgres SQL, one statement each, $N placeholders
        std::vector<ForeignKey> foreign_keys; // add once referenced_table exists (ALTER TABLE ... ADD ...)
        int param_count = 0;                  // the highest $N over all statements
        // $N below param_count that no statement names: a store's fixed ?N numbering with a
        // filter left out. Postgres cannot infer such a parameter's type (42P18), so the driver
        // declares it (text) -- its value is never read.
        std::vector<int> unused_params;
        // A parameter written as the bare operand of
        // IS [NOT] NULL (`?2 IS NULL OR workspace_id = ?2`) gets its OWN number there,
        // $<param_count + k + 1> for null_probes[k] = the store's parameter number. Postgres types a
        // parameter from its first coercion; under IS NULL there is none, so a NULL bound with no
        // declared type fails parse (42P08/42P18) whatever the later `= $2` says. The probe only
        // tests nullness: the driver binds it NULL or '' as text from the store's value, and the
        // store's own $N keeps its type from its other uses.
        std::vector<int> null_probes;
    };

    // `sql` (one statement or a ;-separated script) rendered for Postgres. An
    // Error string names the construct that has no Postgres rendering.
    [[nodiscard]] std::expected<RenderedSql, std::string> render(std::string_view sql);

    // render(), memoised: the scanner is not free per statement while the
    // stores send the same few texts over and over (every prepare renders). render() is pure, so a cached
    // result is exactly render(sql)'s; a failure is never cached (it is rendered again, with
    // its own message). Bounded: a text longer than kRenderCacheMaxTextBytes is rendered
    // every time, and when kRenderCacheMaxEntries are held or kRenderCacheMaxBytes of
    // text would be exceeded the whole cache is dropped and refilled. Thread-safe (one
    // process-wide cache; render() itself runs outside the lock).
    [[nodiscard]] std::expected<RenderedSql, std::string> render_cached(std::string_view sql);

    inline constexpr std::size_t kRenderCacheMaxEntries = 1024;
    inline constexpr std::size_t kRenderCacheMaxTextBytes = 256 * 1024;
    inline constexpr std::size_t kRenderCacheMaxBytes = 16 * 1024 * 1024;

    struct RenderCacheStats
    {
        std::size_t entries = 0;
        std::size_t bytes = 0;     // source + rendered text held, approximate
        std::uint64_t hits = 0;
        std::uint64_t misses = 0;  // rendered (and cached when it succeeded and fit)
        std::uint64_t resets = 0;  // whole-cache drops at a bound
    };
    [[nodiscard]] RenderCacheStats render_cache_stats();
    // Whether `sql` is held right now (tests: a failure or an oversized text never is).
    [[nodiscard]] bool render_cache_holds(std::string_view sql);

    // `sql` split on top-level ';' (literals, quoted identifiers and comments
    // are respected); empty statements dropped; each keeps its own text.
    [[nodiscard]] std::vector<std::string> split_statements(std::string_view sql);

    // "ALTER TABLE <table> ADD <clause>".
    [[nodiscard]] std::string foreign_key_ddl(const ForeignKey& fk);

    // The glob -> anchored POSIX regex conversion kaarne_glob() performs
    // server-side, as a C++ function (render() uses it for a GLOB whose
    // pattern is a string literal; the tests pin both against each other).
    [[nodiscard]] std::string glob_to_regex(std::string_view glob);

    // Postgres-native DDL run once per Kaarne schema before anything else.
    extern const std::string_view kCompatibilityDdl;
} // namespace kaarne::Storage::Pg
