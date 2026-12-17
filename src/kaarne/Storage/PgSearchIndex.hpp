// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

#include "kaarne/Storage/SearchIndex.hpp"

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

// The
// Postgres SearchIndex. Contract: the SAME rows, the SAME raw bm25 and the
// SAME order as Fts5SearchIndex returns for the same corpus and query -- not a
// "comparable" ranking, the identical one, so Search.cpp's blended scores (and
// every tie-break that rests on them) do not move with the backend.
//
// How, per piece:
//   tokens   tokenize() below is SQLite FTS5's default tokenizer (unicode61,
//            remove_diacritics=1) re-implemented in C++: the separator set and
//            the case/diacritic folds are tables taken from a sweep of every
//            codepoint through FTS5 itself, and
//            tests/storage_pg_search_index_test.cpp re-runs that sweep against
//            the linked SQLite on every gate.
//   storage  per corpus, a plain table: the same columns as the FTS5 table,
//            plus ntok (the row's token count, FTS5's column size), tsv (the
//            row's DISTINCT tokens as a tsvector, built here -- Postgres's own
//            parser never runs) and tsv_partial (1 when a token could not be
//            stored in tsv: such a row is always a candidate). A GIN index on
//            tsv. created by create_tables(), with search_corpus_stats:
//            append-only (corpus, nrow, ntok) deltas written by
//            statement-level triggers on the four tables in the writer's own
//            transaction, so SUM per corpus = COUNT(*) / SUM(ntok) without a
//            scan (kStatsDdl in the .cpp says why deltas, not a counter row).
//   matching tsv @@ tsquery is a CANDIDATE filter only (each phrase as the AND
//            of its tokens, a prefix token as `tok:*`, phrases ORed). Every
//            candidate's text is streamed through the tokenizer here and the
//            phrase counted per column (adjacent, same column) -- exactly
//            FTS5's semantics.
//   scores   FTS5's bm25() over the whole table: N and the average row length
//            from search_corpus_stats (a database created before that table
//            existed: COUNT(*)/SUM(ntok) per query), each phrase's document
//            frequency over every row of the table (as xQueryPhrase),
//            instance counts per column (overlapping instances count, as
//            FTS5), k1 = 1.2, b = 0.75, an IDF <= 0 clamped to 1e-6, optional
//            column weights.
//            Same formula, same evaluation order, so the double is the same.
//   order    best (lowest) score first, ties in rowid (insertion) order --
//            what SQLite's ORDER BY ... LIMIT over an FTS5 scan returns.
//
// Cost (disclosed; see tests/pg_search_index_scale_test.cpp):
// a query still reads every row that passes the candidate filter across the
// WHOLE table (not only the scoped rows: the document frequency is table-wide
// in FTS5 too) and streams its text through the tokenizer -- no allocation per
// token, payload columns copied only for the first `limit` matches (the top
// rows past them are fetched by seq), a partial sort to the limit. The corpus
// statistics are an indexed sum over a few hundred delta rows (until autovacuum
// runs after a bulk write, also over their dead versions), not a table scan.
// count_recall_memories of one word is a COUNT(*) over the GIN index (plus the
// rare tsv_partial rows, on their text).
//
// This header carries no engine vocabulary; the SQL lives in PgSearchIndex.cpp
// (allow-listed by tests/search_seam_lint_test.cpp).

namespace kaarne::Storage
{
    namespace PgSearch
    {
        // The tokens FTS5's unicode61 tokenizer produces for `text`, in order:
        // runs of token characters, case-folded and diacritic-stripped; a token
        // that folds to nothing is dropped and takes no position.
        [[nodiscard]] std::vector<std::string> tokenize(std::string_view text);

        // One FTS5 phrase: consecutive tokens; `prefix` = the last token matches
        // any token it is a prefix of (FTS5's "..."*).
        struct Phrase
        {
            std::vector<std::string> tokens;
            bool prefix = false;
        };

        // How many times `phrase` occurs in `column` (start positions; an empty
        // phrase never occurs).
        [[nodiscard]] std::int64_t count_instances(const std::vector<std::string>& column, const Phrase& phrase);

        // FTS5's bm25 for one row. `freq[i]` = phrase i's (weighted) instance
        // count in the row, `idf[i]` its IDF, `row_tokens` the row's token
        // count, `avgdl` the table's average. Lower is better (negated sum).
        [[nodiscard]] double bm25(const std::vector<double>& freq, const std::vector<double>& idf, double row_tokens, double avgdl);

        // FTS5's IDF of a phrase found in `hits` of `rows` rows.
        [[nodiscard]] double idf(std::int64_t rows, std::int64_t hits);

        // The tsvector text for `tokens` (distinct, quoted); `partial` set when a
        // token could not be stored (too long, or not valid UTF-8 for Postgres).
        [[nodiscard]] std::string tsvector_text(const std::vector<std::string>& tokens, bool& partial);

        // The tsquery text of `phrases` (empty: some phrase has no storable
        // token, so no candidate filter can be built).
        [[nodiscard]] std::string tsquery_text(const std::vector<Phrase>& phrases);

        // The search tables' DDL create_tables() runs (Kaarne's dialect: PgDriver
        // renders it), for the render unit case.
        [[nodiscard]] std::string_view table_ddl();

        // The corpus statistics table, its fold function and
        // triggers -- create_tables() runs it after table_ddl() -- and the
        // table's name.
        [[nodiscard]] std::string_view stats_ddl();
        [[nodiscard]] std::string_view stats_table();
    } // namespace PgSearch

    class PgSearchIndex final : public SearchIndex
    {
    public:
        [[nodiscard]] std::expected<void, Error> index_symbol(Database& db, const SymbolSearchDocument& doc) override;
        [[nodiscard]] std::expected<void, Error> delete_file_symbols(Database& db, std::int64_t file_id) override;
        [[nodiscard]] std::expected<void, Error> clear_symbols(Database& db) override;
        [[nodiscard]] std::expected<std::vector<LexicalMatch>, Error> query_symbols(
            Database& db, const SearchTerms& terms, const SymbolSearchFilter& filter, int limit) override;

        [[nodiscard]] std::expected<void, Error> index_memory(
            Database& db, std::string_view memory_id, std::string_view title, std::string_view body) override;
        [[nodiscard]] std::expected<void, Error> update_memory(
            Database& db, std::string_view memory_id, std::string_view title, std::string_view body) override;
        [[nodiscard]] std::expected<void, Error> upsert_memory(
            Database& db, std::string_view memory_id, std::string_view title, std::string_view body) override;
        [[nodiscard]] std::expected<void, Error> delete_memory(Database& db, std::string_view memory_id) override;
        [[nodiscard]] std::expected<std::vector<LexicalMatch>, Error> query_memories(
            Database& db, const SearchTerms& terms, const MemorySearchFilter& filter, int limit) override;
        [[nodiscard]] std::expected<std::vector<MemoryRecallMatch>, Error> recall_memories(
            Database& db, std::string_view word, const MemoryRecallFilter& filter, int limit) override;
        [[nodiscard]] std::expected<std::int64_t, Error> count_recall_memories(
            Database& db, std::string_view word, const MemoryRecallFilter& filter) override;

        [[nodiscard]] std::expected<void, Error> index_work(
            Database& db, std::string_view owner_kind, std::string_view owner_id, std::string_view title, std::string_view body) override;
        [[nodiscard]] std::expected<void, Error> update_work(
            Database& db, std::string_view owner_kind, std::string_view owner_id, std::string_view title, std::string_view body) override;
        [[nodiscard]] std::expected<std::vector<WorkLexicalMatch>, Error> query_work(
            Database& db, const SearchTerms& terms, int limit) override;
        [[nodiscard]] std::expected<std::vector<WorkRecallMatch>, Error> recall_work(
            Database& db, std::string_view word, int limit) override;

        [[nodiscard]] std::expected<void, Error> index_file_lines(
            Database& db, std::int64_t file_id, std::span<const FileLineDocument> lines) override;
        [[nodiscard]] std::expected<void, Error> delete_file_lines(Database& db, std::int64_t file_id) override;
        [[nodiscard]] std::expected<void, Error> clear_file_lines(Database& db) override;
        [[nodiscard]] std::expected<std::vector<FileLineMatch>, Error> query_file_lines(
            Database& db, const SearchTerms& terms, const FileLineSearchFilter& filter, int limit) override;

        [[nodiscard]] bool probe(Database& db) override;

        [[nodiscard]] std::expected<void, Error> create_tables(Database& db) override;

        // The export/import document seam (SearchIndex.hpp).
        [[nodiscard]] bool is_engine_table(std::string_view table) const override;
        [[nodiscard]] std::expected<void, Error> for_each_document(Database& db, SearchCorpus corpus, const SearchDocumentVisitor& visit) override;
        [[nodiscard]] std::expected<std::int64_t, Error> count_documents(Database& db, SearchCorpus corpus) override;
        [[nodiscard]] std::expected<void, Error> clear_documents(Database& db, SearchCorpus corpus) override;
    };
} // namespace kaarne::Storage
