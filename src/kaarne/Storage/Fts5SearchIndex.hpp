// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

#include "kaarne/Storage/SearchIndex.hpp"

namespace kaarne::Storage
{
    // SearchIndex over SQLite FTS5 --
    // the four standalone virtual tables (symbol_fts, memory_fts, work_fts,
    // file_line_fts) this class creates (create_tables: moved their
    // fresh-create DDL here, verbatim, from Schema.cpp's kSchemaDdl). This
    // class's .cpp is, with PgSearchIndex.cpp and Schema.cpp's migration
    // history, one of the files that may hold FTS text
    // (MATCH, bm25(, the *_fts tables, fts5): every statement it runs is
    // character-for-character the one its store used to run, with the same
    // bind order. The FTS5 query syntax (quoted phrases, " OR ", the prefix
    // star) is built here from SearchTerms / a bare word.
    class Fts5SearchIndex final : public SearchIndex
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

        // The FTS5 MATCH expression for `terms`: Phrase -> one quoted phrase
        // ("a b"), AnyWord -> quoted words joined by " OR " ("a" OR "b").
        // Every embedded `"` is doubled (FTS5's escaping inside a phrase), so
        // no user text ever reaches FTS5's query parser as syntax.
        [[nodiscard]] static std::string match_expression(const SearchTerms& terms);
    };
} // namespace kaarne::Storage
