// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

#include "kaarne/Error.hpp"
#include "kaarne/Storage/Database.hpp"

#include <array>
#include <cstdint>
#include <expected>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

// The lexical
// search engine behind one interface. Every store that keeps a search corpus
// in step (MemoryStore, WorkStore, IndexFile/SymbolStoreInternal,
// FileLineIndex, Maintenance) and every reader of one (Search.cpp's four
// arms, recall_word_hits, recall_work_hits) goes through SearchIndex; none of
// them spells engine syntax. The SQLite implementation is Fts5SearchIndex
// (the four FTS5 virtual tables it creates; in-database per backend),
// the Postgres one PgSearchIndex (tsvector + GIN as the candidate
// filter, FTS5's own tokenizer and bm25 reproduced in C++ so both backends
// return the same rows, scores and order); they are the only files allowed to
// hold FTS text -- the search_seam lint (tests/search_seam_lint_test.cpp)
// keeps it that way. An external engine plugs in here without touching the
// ranking.
//
// The split of responsibilities:
//   - the CALLER owns policy: what text to match (query normalisation, which
//     words are long enough for the relaxed OR retry, whether a retry runs at
//     all), the candidate cap, and every score component other than the raw
//     lexical one (exactName, qualifiedPrefix, kindWeight, recency,
//     semanticCosine, the linked-workspace discount);
//   - the IMPLEMENTATION owns the engine: how a phrase / an any-word set / a
//     prefix word is spelled, the scoping joins (repo, superseded, kind,
//     visibility), the raw lexical score and the row order.
//
// Contract every query honours (Search.cpp's tie-breaking depends on it):
// results come back best-first by the raw lexical score, at most `limit`
// rows, in the engine's own order for equal scores -- the caller consumes
// them in exactly that order. `bm25` is the engine's raw score where LOWER is
// better (SQLite's bm25() convention); callers negate it for a total.
//
// Writes run on the caller's connection inside the caller's transaction (if
// any); nothing here begins or commits one.

namespace kaarne::Storage
{
    // What a query matches -- terms, never engine syntax.
    struct SearchTerms
    {
        enum class Mode
        {
            // `terms` holds exactly one string: match it as one exact,
            // adjacent phrase (every engine operator inside it is literal).
            Phrase,
            // `terms` holds one or more words: match any of them (each as a
            // literal one-word phrase). The relaxed retry.
            AnyWord,
        };

        Mode mode = Mode::Phrase;
        std::vector<std::string> terms;

        [[nodiscard]] static SearchTerms phrase(std::string text);
        [[nodiscard]] static SearchTerms any_word(std::vector<std::string> words);
    };

    // ---- symbol corpus (one row per symbol_current symbol) ----

    struct SymbolSearchDocument
    {
        std::string_view symbol_id;
        std::string_view name;
        std::string_view qualified_name;
        std::string_view signature;
        std::string_view body; // empty for every code language (markdown only)
    };

    struct SymbolSearchFilter
    {
        // Given: only symbols whose current file belongs to this repo.
        std::optional<std::int64_t> repo_id;
    };

    struct LexicalMatch
    {
        std::string id; // symbol_id / memory_id
        double bm25{};
    };

    // ---- memory corpus ----

    struct MemorySearchFilter
    {
        // Given: memories of this repo PLUS memories with no repo at all
        // (memory.repo_id is optional by design -- see Search.hpp's search()).
        std::optional<std::int64_t> repo_id;
    };

    // recall_word_hits' filter. Always: live (not superseded) and not
    // kind='session'. `repo_id` as in MemorySearchFilter; `viewer_principal_id`
    // given: visibility='workspace' rows plus that principal's own.
    // Recall's workspace scope, applied in
    // the query so another workspace's rows can never take the per-word
    // candidate slots (it used to be a post-filter after the limit).
    // `workspace_id` given: rows of that workspace plus rows of no workspace
    // (NULL, or a workspace row that no longer exists -- the same rule as the
    // tool's find_memory_scope post-filter). `global_only`: rows with no
    // workspace (same NULL-or-missing rule) AND no repo. `global_only` wins
    // when both are set.
    // `visible_repo_ids` given (the caller's own visible_repo_ids() read for a
    // principal with no explicit repo): only rows with no repo or a repo in
    // that set -- the visible-repos rule, applied before the
    // limit too so invisible rows cannot take candidate slots. An empty
    // set keeps repo-less rows only.
    struct MemoryRecallFilter
    {
        std::optional<std::int64_t> repo_id;
        std::optional<std::int64_t> viewer_principal_id;
        std::optional<std::int64_t> workspace_id;
        bool global_only = false;
        std::optional<std::vector<std::int64_t>> visible_repo_ids;
    };

    struct MemoryRecallMatch
    {
        std::string memory_id;
        std::string title;
        std::string body;
        double bm25{};
        std::optional<std::int64_t> repo_id;
        int importance = 1;     // memory.importance, 0..3 (the caller blends it into the score)
        std::string created_at; // memory.created_at as stored (the caller's mild recency term)
    };

    // ---- work corpus (plans, tasks, questions, goals) ----

    struct WorkLexicalMatch
    {
        std::string owner_kind; // "plan" | "task" | "question" | "goal"
        std::string owner_id;
        double bm25{};
    };

    // recall_work_hits' row: each match resolved to its live plan (not
    // superseded) / task / question in the same pass; a match whose entity
    // is gone or superseded (and every goal) is not returned.
    struct WorkRecallMatch
    {
        std::string owner_kind;
        std::string owner_id;
        std::string status;
        std::string title;
        std::string body;
        std::int64_t workspace_id{};
        double bm25{};
    };

    // ---- file-line corpus (text-mode files, one row per non-empty line) ----

    struct FileLineDocument
    {
        std::int64_t line_no{};
        std::string_view text;
    };

    struct FileLineSearchFilter
    {
        std::optional<std::int64_t> repo_id;
    };

    struct FileLineMatch
    {
        std::int64_t file_id{};
        std::int64_t line_no{};
        std::string text;
        double bm25{};
        std::string path;
        std::int64_t repo_id{};
    };

    // ---- EXPORT/IMPORT (StorageExport.hpp): a corpus's DOCUMENTS ----
    //
    // An export never copies an engine's index (FTS5's virtual tables and their
    // shadow tables, PgSearchIndex's tsvector tables): it carries the DOCUMENTS
    // the stores fed in through index_* -- in the engine's insertion order, so
    // equal-score ties come back in the same order after the import re-feeds them
    // through the same index_* calls and the TARGET engine builds its own index.
    enum class SearchCorpus
    {
        Symbols,   // index_symbol
        Memories,  // index_memory
        Work,      // index_work
        FileLines, // index_file_lines
    };

    inline constexpr std::array<SearchCorpus, 4> kSearchCorpora{SearchCorpus::Symbols, SearchCorpus::Memories, SearchCorpus::Work,
                                                                SearchCorpus::FileLines};

    // "symbols" | "memories" | "work" | "file_lines" -- the export's section names.
    [[nodiscard]] std::string_view search_corpus_name(SearchCorpus corpus);
    [[nodiscard]] std::optional<SearchCorpus> parse_search_corpus(std::string_view name);

    struct SearchCorpusField
    {
        std::string_view name;
        bool integer = false; // delivered as decimal text, exported as a JSON number
    };

    // The document fields of `corpus`, in the order for_each_document delivers them:
    //   symbols    symbol_id, name, qualified_name, signature, body
    //   memories   memory_id, title, body
    //   work       owner_kind, owner_id, title, body
    //   file_lines file_id (integer), line_no (integer), text
    [[nodiscard]] std::span<const SearchCorpusField> search_corpus_fields(SearchCorpus corpus);

    // One document's fields (search_corpus_fields order; NULL reads as "").
    using SearchDocumentVisitor = std::function<std::expected<void, Error>(std::vector<std::string>&& fields)>;

    class SearchIndex
    {
    public:
        virtual ~SearchIndex() = default;

        // True for a table this ENGINE owns (its corpus
        // tables and, on FTS5, their shadow tables) -- an export skips them and
        // carries the documents instead.
        [[nodiscard]] virtual bool is_engine_table(std::string_view table) const = 0;

        // Every document of `corpus`, in insertion order (FTS5 rowid / seq).
        // The first visitor error stops the walk and is returned.
        [[nodiscard]] virtual std::expected<void, Error> for_each_document(Database& db, SearchCorpus corpus,
                                                                           const SearchDocumentVisitor& visit) = 0;
        [[nodiscard]] virtual std::expected<std::int64_t, Error> count_documents(Database& db, SearchCorpus corpus) = 0;
        // Drops every document of `corpus` (an import's target, before the re-feed).
        [[nodiscard]] virtual std::expected<void, Error> clear_documents(Database& db, SearchCorpus corpus) = 0;

        // Symbols.
        [[nodiscard]] virtual std::expected<void, Error> index_symbol(Database& db, const SymbolSearchDocument& doc) = 0;
        // Drops the entries of every symbol currently recorded for `file_id`
        // in symbol_current -- call it BEFORE symbol_current is cleared.
        [[nodiscard]] virtual std::expected<void, Error> delete_file_symbols(Database& db, std::int64_t file_id) = 0;
        [[nodiscard]] virtual std::expected<void, Error> clear_symbols(Database& db) = 0;
        [[nodiscard]] virtual std::expected<std::vector<LexicalMatch>, Error> query_symbols(
            Database& db, const SearchTerms& terms, const SymbolSearchFilter& filter, int limit) = 0;

        // Memories.
        [[nodiscard]] virtual std::expected<void, Error> index_memory(
            Database& db, std::string_view memory_id, std::string_view title, std::string_view body) = 0;
        [[nodiscard]] virtual std::expected<void, Error> update_memory(
            Database& db, std::string_view memory_id, std::string_view title, std::string_view body) = 0;
        // Updates the entry when one exists for `memory_id`, inserts it otherwise.
        [[nodiscard]] virtual std::expected<void, Error> upsert_memory(
            Database& db, std::string_view memory_id, std::string_view title, std::string_view body) = 0;
        // Drops the entry of a purged
        // memory (MemoryRetention.cpp's purge, the only memory delete there is).
        // No entry is not an error.
        [[nodiscard]] virtual std::expected<void, Error> delete_memory(Database& db, std::string_view memory_id) = 0;
        [[nodiscard]] virtual std::expected<std::vector<LexicalMatch>, Error> query_memories(
            Database& db, const SearchTerms& terms, const MemorySearchFilter& filter, int limit) = 0;
        // Prefix match of one bare alphanumeric word (the recall reducer's guarantee).
        // Row order (the one exception to the best-first-by-
        // raw-score contract above): critical rows (importance 3, the pinned
        // tier) first, then the lexical score with a title hit weighted above a
        // body hit, so a long standing rule is still a candidate for a common
        // word. `bm25` stays the engine's raw, unweighted score.
        [[nodiscard]] virtual std::expected<std::vector<MemoryRecallMatch>, Error> recall_memories(
            Database& db, std::string_view word, const MemoryRecallFilter& filter, int limit) = 0;
        // How many memories inside `filter` prefix-match `word` (recall's
        // document frequency); an empty `word` counts every memory inside
        // `filter` (recall's corpus size).
        [[nodiscard]] virtual std::expected<std::int64_t, Error> count_recall_memories(
            Database& db, std::string_view word, const MemoryRecallFilter& filter) = 0;

        // Work items.
        [[nodiscard]] virtual std::expected<void, Error> index_work(
            Database& db, std::string_view owner_kind, std::string_view owner_id, std::string_view title, std::string_view body) = 0;
        [[nodiscard]] virtual std::expected<void, Error> update_work(
            Database& db, std::string_view owner_kind, std::string_view owner_id, std::string_view title, std::string_view body) = 0;
        [[nodiscard]] virtual std::expected<std::vector<WorkLexicalMatch>, Error> query_work(
            Database& db, const SearchTerms& terms, int limit) = 0;
        // Prefix match of one bare word, as recall_memories.
        [[nodiscard]] virtual std::expected<std::vector<WorkRecallMatch>, Error> recall_work(
            Database& db, std::string_view word, int limit) = 0;

        // File lines.
        [[nodiscard]] virtual std::expected<void, Error> index_file_lines(
            Database& db, std::int64_t file_id, std::span<const FileLineDocument> lines) = 0;
        [[nodiscard]] virtual std::expected<void, Error> delete_file_lines(Database& db, std::int64_t file_id) = 0;
        [[nodiscard]] virtual std::expected<void, Error> clear_file_lines(Database& db) = 0;
        [[nodiscard]] virtual std::expected<std::vector<FileLineMatch>, Error> query_file_lines(
            Database& db, const SearchTerms& terms, const FileLineSearchFilter& filter, int limit) = 0;

        // Whether the engine is available on `db` (a throwaway connection:
        // it may leave a temp object behind).
        [[nodiscard]] virtual bool probe(Database& db) = 0;

        // The engine's own tables -- each backend
        // owns its search storage. ensure_schema's fresh create calls this
        // once, right after kSchemaDdl, inside its transaction. Fts5SearchIndex
        // runs the four FTS5 virtual tables' DDL (moved verbatim out of
        // kSchemaDdl; SQLite's schema is unchanged); PgSearchIndex creates its
        // plain tables and GIN indexes. Migration steps that rebuilt an FTS5
        // table are SQLite-only history and keep their own DDL in Schema.cpp.
        [[nodiscard]] virtual std::expected<void, Error> create_tables(Database& db) = 0;
    };

    namespace SearchIndexDetail
    {
        // The WHERE tail every recall-corpus query shares (recall_memories and
        // count_recall_memories, on every engine): live, not kind='session',
        // then the MemoryRecallFilter scoping. `m` is the memory row alias;
        // `where` starts with " AND ". No engine syntax in it.
        struct RecallScopeSql
        {
            std::string where;
            std::vector<std::int64_t> binds; // in placeholder order
        };

        [[nodiscard]] RecallScopeSql recall_scope_sql(const MemoryRecallFilter& filter);
    } // namespace SearchIndexDetail

    // The search engine for `db`'s backend: Fts5SearchIndex for SQLite,
    // PgSearchIndex for Postgres. Stateless; the reference stays
    // valid for the process lifetime and is safe to use from any thread.
    [[nodiscard]] SearchIndex& search_index(Database& db);
} // namespace kaarne::Storage
