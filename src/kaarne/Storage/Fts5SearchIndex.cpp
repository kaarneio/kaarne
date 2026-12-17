// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Storage/Fts5SearchIndex.hpp"

#include "kaarne/Storage/PgSearchIndex.hpp"
#include "kaarne/Storage/Statement.hpp"

#include <array>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

// Every FTS5 statement Kaarne runs.

namespace kaarne::Storage
{
    SearchTerms SearchTerms::phrase(std::string text)
    {
        SearchTerms out;
        out.mode = Mode::Phrase;
        out.terms.push_back(std::move(text));
        return out;
    }

    SearchTerms SearchTerms::any_word(std::vector<std::string> words)
    {
        SearchTerms out;
        out.mode = Mode::AnyWord;
        out.terms = std::move(words);
        return out;
    }

    // ---- the corpus vocabulary every engine shares ----

    std::string_view search_corpus_name(SearchCorpus corpus)
    {
        switch (corpus)
        {
        case SearchCorpus::Symbols:
            return "symbols";
        case SearchCorpus::Memories:
            return "memories";
        case SearchCorpus::Work:
            return "work";
        case SearchCorpus::FileLines:
            return "file_lines";
        }
        return "unknown";
    }

    std::optional<SearchCorpus> parse_search_corpus(std::string_view name)
    {
        for (const SearchCorpus corpus : kSearchCorpora)
        {
            if (search_corpus_name(corpus) == name)
            {
                return corpus;
            }
        }
        return std::nullopt;
    }

    std::span<const SearchCorpusField> search_corpus_fields(SearchCorpus corpus)
    {
        static constexpr std::array<SearchCorpusField, 5> kSymbols{{{"symbol_id"}, {"name"}, {"qualified_name"}, {"signature"}, {"body"}}};
        static constexpr std::array<SearchCorpusField, 3> kMemories{{{"memory_id"}, {"title"}, {"body"}}};
        static constexpr std::array<SearchCorpusField, 4> kWork{{{"owner_kind"}, {"owner_id"}, {"title"}, {"body"}}};
        static constexpr std::array<SearchCorpusField, 3> kFileLines{{{"file_id", true}, {"line_no", true}, {"text"}}};
        switch (corpus)
        {
        case SearchCorpus::Symbols:
            return kSymbols;
        case SearchCorpus::Memories:
            return kMemories;
        case SearchCorpus::Work:
            return kWork;
        case SearchCorpus::FileLines:
            return kFileLines;
        }
        return {};
    }

    SearchIndex& search_index(Database& db)
    {
        // The engine follows the connection's backend. Both are
        // stateless, so one shared instance each serves every thread.
        static Fts5SearchIndex fts5;
        static PgSearchIndex postgres;
        if (db.dialect() == Dialect::Postgres)
        {
            return postgres;
        }
        return fts5;
    }

    namespace
    {
        // Wraps `query` as a single FTS5 phrase
        // literal -- safe against FTS5's own query syntax (AND/OR/NOT/*/column:
        // etc. all lose their special meaning inside a quoted phrase), by
        // doubling any embedded `"` (FTS5's own escaping rule for a literal
        // quote inside a phrase).
        [[nodiscard]] std::string fts_phrase(std::string_view query)
        {
            std::string escaped;
            escaped.reserve(query.size() + 2);
            escaped.push_back('"');
            for (const char c : query)
            {
                if (c == '"')
                {
                    escaped.push_back('"');
                }
                escaped.push_back(c);
            }
            escaped.push_back('"');
            return escaped;
        }

        // Shared tail of the three "MATCH ? [AND <repo> = ?] ... LIMIT ?" queries:
        // binds match, the optional repo, then the limit, exactly as each
        // Search.cpp pass did.
        [[nodiscard]] std::expected<void, Error> bind_match_repo_limit(
            Statement& stmt, std::string_view match_expr, std::optional<std::int64_t> repo_id, int limit)
        {
            if (auto r = stmt.bind(1, match_expr); !r)
            {
                return std::unexpected(r.error());
            }
            int limit_index = 2;
            if (repo_id)
            {
                if (auto r = stmt.bind(2, *repo_id); !r)
                {
                    return std::unexpected(r.error());
                }
                limit_index = 3;
            }
            if (auto r = stmt.bind(limit_index, static_cast<std::int64_t>(limit)); !r)
            {
                return std::unexpected(r.error());
            }
            return {};
        }

        // (id, bm25) rows in statement order.
        [[nodiscard]] std::expected<std::vector<LexicalMatch>, Error> collect_lexical(Statement& stmt)
        {
            std::vector<LexicalMatch> out;
            while (true)
            {
                auto row = stmt.step();
                if (!row)
                {
                    return std::unexpected(row.error());
                }
                if (!*row)
                {
                    break;
                }
                out.push_back(LexicalMatch{.id = stmt.column_text(0), .bm25 = stmt.column_double(1)});
            }
            return out;
        }

        // memory_fts INSERT -- was MemoryStore.cpp:174 (remember), :422 (the
        // self-heal's insert arm), :766 (import) and :1350 (touch_session).
        [[nodiscard]] std::expected<void, Error> insert_memory_row(
            Database& db, std::string_view memory_id, std::string_view title, std::string_view body)
        {
            auto fts = Statement::create(db, "INSERT INTO memory_fts (memory_id, title, body) VALUES (?, ?, ?)");
            if (!fts)
            {
                return std::unexpected(fts.error());
            }
            if (auto r = fts->bind(1, memory_id); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = fts->bind(2, title); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = fts->bind(3, body); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = fts->step(); !r)
            {
                return std::unexpected(r.error());
            }
            return {};
        }

        // memory_fts UPDATE -- was MemoryStore.cpp:398 (the self-heal's update
        // arm) and :1255 (touch_session).
        [[nodiscard]] std::expected<void, Error> update_memory_row(
            Database& db, std::string_view memory_id, std::string_view title, std::string_view body)
        {
            auto fts_update = Statement::create(db, "UPDATE memory_fts SET title = ?, body = ? WHERE memory_id = ?");
            if (!fts_update)
            {
                return std::unexpected(fts_update.error());
            }
            if (auto r = fts_update->bind(1, title); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = fts_update->bind(2, body); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = fts_update->bind(3, memory_id); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = fts_update->step(); !r)
            {
                return std::unexpected(r.error());
            }
            return {};
        }
    } // namespace

    std::string Fts5SearchIndex::match_expression(const SearchTerms& terms)
    {
        if (terms.mode == SearchTerms::Mode::Phrase)
        {
            return fts_phrase(terms.terms.empty() ? std::string_view{} : std::string_view(terms.terms.front()));
        }
        // The <3-char word filter stays with the caller -- that is search
        // policy, not syntax.
        std::string or_match;
        for (const auto& word : terms.terms)
        {
            if (!or_match.empty())
            {
                or_match += " OR ";
            }
            or_match += fts_phrase(word);
        }
        return or_match;
    }

    // ---- symbols ----

    std::expected<void, Error> Fts5SearchIndex::index_symbol(Database& db, const SymbolSearchDocument& doc)
    {
        auto stmt = Statement::create(
            db,
            "INSERT INTO symbol_fts (symbol_id, name, qualified_name, signature, body) VALUES (?, ?, ?, ?, ?)");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = stmt->bind(1, doc.symbol_id); !r)
        {
            return r;
        }
        if (auto r = stmt->bind(2, doc.name); !r)
        {
            return r;
        }
        if (auto r = stmt->bind(3, doc.qualified_name); !r)
        {
            return r;
        }
        if (auto r = stmt->bind(4, doc.signature); !r)
        {
            return r;
        }
        if (auto r = stmt->bind(5, doc.body); !r)
        {
            return r;
        }
        if (auto r = stmt->step(); !r)
        {
            return std::unexpected(r.error());
        }
        return {};
    }

    std::expected<void, Error> Fts5SearchIndex::delete_file_symbols(Database& db, std::int64_t file_id)
    {
        auto clear_fts = Statement::create(
            db,
            "DELETE FROM symbol_fts WHERE symbol_id IN "
            "(SELECT symbol_id FROM symbol_current WHERE file_id = ?)");
        if (!clear_fts)
        {
            return std::unexpected(clear_fts.error());
        }
        if (auto r = clear_fts->bind(1, file_id); !r)
        {
            return r;
        }
        if (auto r = clear_fts->step(); !r)
        {
            return std::unexpected(r.error());
        }
        return {};
    }

    std::expected<void, Error> Fts5SearchIndex::clear_symbols(Database& db)
    {
        return db.execute("DELETE FROM symbol_fts;");
    }

    std::expected<std::vector<LexicalMatch>, Error> Fts5SearchIndex::query_symbols(
        Database& db, const SearchTerms& terms, const SymbolSearchFilter& filter, int limit)
    {
        const auto& repo_id = filter.repo_id;
        auto fts_stmt = Statement::create(
            db,
            repo_id
                ? "SELECT symbol_fts.symbol_id, bm25(symbol_fts) FROM symbol_fts "
                  "JOIN symbol_current ON symbol_current.symbol_id = symbol_fts.symbol_id "
                  "JOIN file ON file.file_id = symbol_current.file_id "
                  "WHERE symbol_fts MATCH ? AND file.repo_id = ? ORDER BY bm25(symbol_fts) LIMIT ?"
                : "SELECT symbol_id, bm25(symbol_fts) FROM symbol_fts WHERE symbol_fts MATCH ? ORDER BY bm25(symbol_fts) LIMIT ?");
        if (!fts_stmt)
        {
            return std::unexpected(fts_stmt.error());
        }
        if (auto r = bind_match_repo_limit(*fts_stmt, match_expression(terms), repo_id, limit); !r)
        {
            return std::unexpected(r.error());
        }
        return collect_lexical(*fts_stmt);
    }

    // ---- memories ----

    std::expected<void, Error> Fts5SearchIndex::index_memory(
        Database& db, std::string_view memory_id, std::string_view title, std::string_view body)
    {
        return insert_memory_row(db, memory_id, title, body);
    }

    std::expected<void, Error> Fts5SearchIndex::update_memory(
        Database& db, std::string_view memory_id, std::string_view title, std::string_view body)
    {
        return update_memory_row(db, memory_id, title, body);
    }

    // Exists-check, then UPDATE or INSERT (the memory_fts self-heal).
    std::expected<void, Error> Fts5SearchIndex::upsert_memory(
        Database& db, std::string_view memory_id, std::string_view title, std::string_view body)
    {
        auto fts_exists = Statement::create(db, "SELECT 1 FROM memory_fts WHERE memory_id = ?");
        if (!fts_exists)
        {
            return std::unexpected(fts_exists.error());
        }
        if (auto r = fts_exists->bind(1, memory_id); !r)
        {
            return std::unexpected(r.error());
        }
        auto fts_row = fts_exists->step();
        if (!fts_row)
        {
            return std::unexpected(fts_row.error());
        }
        if (*fts_row)
        {
            return update_memory_row(db, memory_id, title, body);
        }
        return insert_memory_row(db, memory_id, title, body);
    }

    // The purge of a long-superseded
    // memory removes its FTS row with the memory row, in the caller's
    // transaction.
    std::expected<void, Error> Fts5SearchIndex::delete_memory(Database& db, std::string_view memory_id)
    {
        auto stmt = Statement::create(db, "DELETE FROM memory_fts WHERE memory_id = ?");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = stmt->bind(1, memory_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = stmt->step(); !r)
        {
            return std::unexpected(r.error());
        }
        return {};
    }

    std::expected<std::vector<LexicalMatch>, Error> Fts5SearchIndex::query_memories(
        Database& db, const SearchTerms& terms, const MemorySearchFilter& filter, int limit)
    {
        const auto& repo_id = filter.repo_id;
        auto fts_stmt = Statement::create(
            db,
            repo_id ? "SELECT memory_fts.memory_id, bm25(memory_fts) FROM memory_fts "
                      "JOIN memory ON memory.memory_id = memory_fts.memory_id "
                      "WHERE memory_fts MATCH ? AND (memory.repo_id = ? OR memory.repo_id IS NULL) "
                      "ORDER BY bm25(memory_fts) LIMIT ?"
                    : "SELECT memory_id, bm25(memory_fts) FROM memory_fts WHERE memory_fts MATCH ? ORDER BY bm25(memory_fts) LIMIT ?");
        if (!fts_stmt)
        {
            return std::unexpected(fts_stmt.error());
        }
        if (auto r = bind_match_repo_limit(*fts_stmt, match_expression(terms), repo_id, limit); !r)
        {
            return std::unexpected(r.error());
        }
        return collect_lexical(*fts_stmt);
    }

    namespace SearchIndexDetail
    {
        // Declared in SearchIndex.hpp (PgSearchIndex scopes recall
        // with the same text). Binds go after any MATCH bind here.
        RecallScopeSql recall_scope_sql(const MemoryRecallFilter& filter)
        {
            RecallScopeSql out;
            out.where = " AND m.superseded_by IS NULL AND m.kind != 'session'";
            if (filter.repo_id)
            {
                out.where += " AND (m.repo_id = ? OR m.repo_id IS NULL)";
                out.binds.push_back(*filter.repo_id);
            }
            if (filter.viewer_principal_id)
            {
                out.where += " AND (m.visibility = 'workspace' OR m.author_id = ?)";
                out.binds.push_back(*filter.viewer_principal_id);
            }
            // The visible-repos skip, before the LIMIT
            // (recall_word_hits keeps its per-row skip as a backstop).
            if (filter.visible_repo_ids)
            {
                if (filter.visible_repo_ids->empty())
                {
                    out.where += " AND m.repo_id IS NULL";
                }
                else
                {
                    out.where += " AND (m.repo_id IS NULL OR m.repo_id IN (";
                    for (std::size_t i = 0; i < filter.visible_repo_ids->size(); ++i)
                    {
                        out.where += i == 0 ? "?" : ", ?";
                        out.binds.push_back((*filter.visible_repo_ids)[i]);
                    }
                    out.where += "))";
                }
            }
            // The tool's workspace post-filter, moved in
            // front of the LIMIT. "No workspace" = NULL or a workspace row that
            // no longer exists (find_memory_scope's LEFT JOIN reads both as "").
            constexpr const char* kNoWorkspace =
                "(m.workspace_id IS NULL OR NOT EXISTS (SELECT 1 FROM workspace w WHERE w.workspace_id = m.workspace_id))";
            if (filter.global_only)
            {
                out.where += std::string(" AND ") + kNoWorkspace + " AND m.repo_id IS NULL";
            }
            else if (filter.workspace_id)
            {
                out.where += std::string(" AND (m.workspace_id = ? OR ") + kNoWorkspace + ")";
                out.binds.push_back(*filter.workspace_id);
            }
            return out;
        }
    } // namespace SearchIndexDetail

    namespace
    {
        using SearchIndexDetail::recall_scope_sql;

        // `"word"*` -- a quoted single-token phrase with the prefix star
        // OUTSIDE the quotes, FTS5's own prefix-phrase syntax. The word is
        // reducer-guaranteed alphanumeric, so the quoting is belt and
        // braces, not load-bearing escaping.
        [[nodiscard]] std::string recall_prefix_match(std::string_view word)
        {
            std::string match = "\"";
            match += word;
            match += "\"*";
            return match;
        }

        // recall's candidate order weights a title hit above a body hit
        // (memory_fts columns: memory_id UNINDEXED, title, body).
        constexpr const char* kRecallWeightedBm25 = "bm25(memory_fts, 0.0, 3.0, 1.0)";
    } // namespace

    std::expected<std::vector<MemoryRecallMatch>, Error> Fts5SearchIndex::recall_memories(
        Database& db, std::string_view word, const MemoryRecallFilter& filter, int limit)
    {
        const auto scope = recall_scope_sql(filter);
        // Critical rows first (the pinned tier is always a candidate for a
        // word it contains, however long its body), then the title-weighted
        // lexical order; the raw bm25 is still what comes back.
        std::string sql =
            "SELECT m.memory_id, m.title, m.body, bm25(memory_fts), m.repo_id, m.importance, COALESCE(m.created_at, '') "
            "FROM memory_fts JOIN memory m ON m.memory_id = memory_fts.memory_id "
            "WHERE memory_fts MATCH ?";
        sql += scope.where;
        sql += " ORDER BY (m.importance >= 3) DESC, ";
        sql += kRecallWeightedBm25;
        sql += " LIMIT ?";

        auto stmt = Statement::create(db, sql);
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        int index = 1;
        if (auto r = stmt->bind(index++, recall_prefix_match(word)); !r)
        {
            return std::unexpected(r.error());
        }
        for (const auto value : scope.binds)
        {
            if (auto r = stmt->bind(index++, value); !r)
            {
                return std::unexpected(r.error());
            }
        }
        if (auto r = stmt->bind(index, static_cast<std::int64_t>(limit)); !r)
        {
            return std::unexpected(r.error());
        }

        std::vector<MemoryRecallMatch> out;
        for (;;)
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
            out.push_back(MemoryRecallMatch{
                .memory_id = stmt->column_text(0),
                .title = stmt->column_text(1),
                .body = stmt->column_text(2),
                .bm25 = stmt->column_double(3),
                .repo_id = stmt->column_is_null(4) ? std::nullopt : std::optional<std::int64_t>(stmt->column_int64(4)),
                .importance = static_cast<int>(stmt->column_int64(5)),
                .created_at = stmt->column_text(6),
            });
        }
        return out;
    }

    std::expected<std::int64_t, Error> Fts5SearchIndex::count_recall_memories(
        Database& db, std::string_view word, const MemoryRecallFilter& filter)
    {
        const auto scope = recall_scope_sql(filter);
        std::string sql = word.empty() ? "SELECT COUNT(*) FROM memory m WHERE 1 = 1"
                                       : "SELECT COUNT(*) FROM memory_fts JOIN memory m ON m.memory_id = memory_fts.memory_id "
                                         "WHERE memory_fts MATCH ?";
        sql += scope.where;

        auto stmt = Statement::create(db, sql);
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        int index = 1;
        if (!word.empty())
        {
            if (auto r = stmt->bind(index++, recall_prefix_match(word)); !r)
            {
                return std::unexpected(r.error());
            }
        }
        for (const auto value : scope.binds)
        {
            if (auto r = stmt->bind(index++, value); !r)
            {
                return std::unexpected(r.error());
            }
        }
        auto row = stmt->step();
        if (!row)
        {
            return std::unexpected(row.error());
        }
        return *row ? stmt->column_int64(0) : 0;
    }

    // ---- work items ----

    std::expected<void, Error> Fts5SearchIndex::index_work(
        Database& db, std::string_view owner_kind, std::string_view owner_id, std::string_view title, std::string_view body)
    {
        auto stmt = Statement::create(
            db, "INSERT INTO work_fts (owner_kind, owner_id, title, body) VALUES (?, ?, ?, ?)");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = stmt->bind(1, owner_kind); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = stmt->bind(2, owner_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = stmt->bind(3, title); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = stmt->bind(4, body); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = stmt->step(); !r)
        {
            return std::unexpected(r.error());
        }
        return {};
    }

    // owner_kind/owner_id are
    // UNINDEXED columns, so an ordinary UPDATE against them works exactly
    // like it would on a regular table -- no DELETE+re-INSERT dance needed.
    std::expected<void, Error> Fts5SearchIndex::update_work(
        Database& db, std::string_view owner_kind, std::string_view owner_id, std::string_view title, std::string_view body)
    {
        auto stmt = Statement::create(
            db, "UPDATE work_fts SET title = ?, body = ? WHERE owner_kind = ? AND owner_id = ?");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = stmt->bind(1, title); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = stmt->bind(2, body); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = stmt->bind(3, owner_kind); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = stmt->bind(4, owner_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = stmt->step(); !r)
        {
            return std::unexpected(r.error());
        }
        return {};
    }

    std::expected<std::vector<WorkLexicalMatch>, Error> Fts5SearchIndex::query_work(Database& db, const SearchTerms& terms, int limit)
    {
        auto fts_stmt = Statement::create(
            db,
            "SELECT owner_kind, owner_id, bm25(work_fts) FROM work_fts WHERE work_fts MATCH ? "
            "ORDER BY bm25(work_fts) LIMIT ?");
        if (!fts_stmt)
        {
            return std::unexpected(fts_stmt.error());
        }
        if (auto r = fts_stmt->bind(1, match_expression(terms)); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = fts_stmt->bind(2, static_cast<std::int64_t>(limit)); !r)
        {
            return std::unexpected(r.error());
        }

        std::vector<WorkLexicalMatch> out;
        while (true)
        {
            auto row = fts_stmt->step();
            if (!row)
            {
                return std::unexpected(row.error());
            }
            if (!*row)
            {
                break;
            }
            out.push_back(WorkLexicalMatch{
                .owner_kind = fts_stmt->column_text(0),
                .owner_id = fts_stmt->column_text(1),
                .bm25 = fts_stmt->column_double(2),
            });
        }
        return out;
    }

    std::expected<std::vector<WorkRecallMatch>, Error> Fts5SearchIndex::recall_work(Database& db, std::string_view word, int limit)
    {
        // `word*` -- the prefix star; `word` is a bare token by the recall
        // reducer's guarantee, so no FTS escaping is needed here. The joins
        // resolve each FTS row to its live entity in one pass; a superseded
        // plan simply fails its join arm and disappears.
        auto stmt = Statement::create(
            db,
            "SELECT w.owner_kind, w.owner_id, "
            "COALESCE(p.status, t.status, q.status), COALESCE(p.title, t.title, q.title), "
            "COALESCE(p.summary, t.body, q.body, ''), "
            "COALESCE(p.workspace_id, t.workspace_id, q.workspace_id), bm25(work_fts) "
            "FROM work_fts w "
            "LEFT JOIN plan p ON w.owner_kind = 'plan' AND p.plan_id = w.owner_id AND p.superseded_by IS NULL "
            "LEFT JOIN task t ON w.owner_kind = 'task' AND t.task_id = w.owner_id "
            "LEFT JOIN question q ON w.owner_kind = 'question' AND q.question_id = w.owner_id "
            "WHERE work_fts MATCH ? AND (p.plan_id IS NOT NULL OR t.task_id IS NOT NULL OR q.question_id IS NOT NULL) "
            "ORDER BY bm25(work_fts) LIMIT ?");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = stmt->bind(1, std::string(word) + "*"); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = stmt->bind(2, static_cast<std::int64_t>(limit)); !r)
        {
            return std::unexpected(r.error());
        }

        std::vector<WorkRecallMatch> out;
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
            out.push_back(WorkRecallMatch{
                .owner_kind = stmt->column_text(0),
                .owner_id = stmt->column_text(1),
                .status = stmt->column_text(2),
                .title = stmt->column_text(3),
                .body = stmt->column_text(4),
                .workspace_id = stmt->column_int64(5),
                .bm25 = stmt->column_double(6),
            });
        }
        return out;
    }

    // ---- file lines ----

    // The insert is prepared once and reset per line.
    std::expected<void, Error> Fts5SearchIndex::index_file_lines(
        Database& db, std::int64_t file_id, std::span<const FileLineDocument> lines)
    {
        auto insert = Statement::create(db, "INSERT INTO file_line_fts (file_id, line_no, text) VALUES (?, ?, ?)");
        if (!insert)
        {
            return std::unexpected(insert.error());
        }
        for (const auto& line : lines)
        {
            if (auto r = insert->reset(); !r)
            {
                return r;
            }
            if (auto r = insert->bind(1, file_id); !r)
            {
                return r;
            }
            if (auto r = insert->bind(2, line.line_no); !r)
            {
                return r;
            }
            if (auto r = insert->bind(3, line.text); !r)
            {
                return r;
            }
            if (auto r = insert->step(); !r)
            {
                return std::unexpected(r.error());
            }
        }
        return {};
    }

    std::expected<void, Error> Fts5SearchIndex::delete_file_lines(Database& db, std::int64_t file_id)
    {
        auto stmt = Statement::create(db, "DELETE FROM file_line_fts WHERE file_id = ?");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = stmt->bind(1, file_id); !r)
        {
            return r;
        }
        if (auto r = stmt->step(); !r)
        {
            return std::unexpected(r.error());
        }
        return {};
    }

    std::expected<void, Error> Fts5SearchIndex::clear_file_lines(Database& db)
    {
        return db.execute("DELETE FROM file_line_fts;");
    }

    std::expected<std::vector<FileLineMatch>, Error> Fts5SearchIndex::query_file_lines(
        Database& db, const SearchTerms& terms, const FileLineSearchFilter& filter, int limit)
    {
        const auto& repo_id = filter.repo_id;
        auto stmt = Statement::create(
            db,
            repo_id
                ? "SELECT file_line_fts.file_id, file_line_fts.line_no, file_line_fts.text, bm25(file_line_fts), file.path, file.repo_id "
                  "FROM file_line_fts JOIN file ON file.file_id = file_line_fts.file_id "
                  "WHERE file_line_fts MATCH ? AND file.repo_id = ? ORDER BY bm25(file_line_fts) LIMIT ?"
                : "SELECT file_line_fts.file_id, file_line_fts.line_no, file_line_fts.text, bm25(file_line_fts), file.path, file.repo_id "
                  "FROM file_line_fts JOIN file ON file.file_id = file_line_fts.file_id "
                  "WHERE file_line_fts MATCH ? ORDER BY bm25(file_line_fts) LIMIT ?");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = bind_match_repo_limit(*stmt, match_expression(terms), repo_id, limit); !r)
        {
            return std::unexpected(r.error());
        }

        std::vector<FileLineMatch> out;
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
            FileLineMatch match;
            match.file_id = stmt->column_int64(0);
            match.line_no = stmt->column_int64(1);
            match.text = stmt->column_text(2);
            match.bm25 = stmt->column_double(3);
            match.path = stmt->column_text(4);
            match.repo_id = stmt->column_int64(5);
            out.push_back(std::move(match));
        }
        return out;
    }

    // True when this SQLite build can create an FTS5 virtual table (Maintenance::probe_fts5 delegates here).
    bool Fts5SearchIndex::probe(Database& db)
    {
        return db.execute("CREATE VIRTUAL TABLE temp.kaarne_storage_check_fts USING fts5(x)").has_value();
    }

    // The fresh-create DDL of the four FTS5 tables,
    // moved here from Schema.cpp's kSchemaDdl. The text inside the literal is
    // byte-for-byte what kSchemaDdl carried (indentation included -- SQLite
    // stores each CREATE statement's own text in sqlite_master), so a fresh
    // SQLite database is unchanged; the comments are kSchemaDdl's too.
    std::expected<void, Error> Fts5SearchIndex::create_tables(Database& db)
    {
        return db.execute(R"sql(
            -- `body`: markdown section body text only,
            -- empty for every code language -- see LanguageSpec::index_body_in_fts.
            CREATE VIRTUAL TABLE symbol_fts USING fts5(
                symbol_id UNINDEXED,
                name,
                qualified_name,
                signature,
                body
            );

            CREATE VIRTUAL TABLE memory_fts USING fts5(
                memory_id UNINDEXED,
                title,
                body
            );

            -- v18: one FTS corpus for BOTH work entities -- plans
            -- and tasks are searched together (`scope:"work"`), so two
            -- virtual tables would just force every query to UNION them.
            -- owner_kind/owner_id disambiguate on the way back out, same
            -- role embedding's own (owner_kind, owner_id) pair plays.
            CREATE VIRTUAL TABLE work_fts USING fts5(
                owner_kind UNINDEXED,
                owner_id UNINDEXED,
                title,
                body
            );

            -- One row per non-empty line of a text-mode
            -- file's current blob (file_state.analysis_mode == 'text' -- a
            -- file whose language has no grammar, stored as bytes but
            -- never symbol-parsed: CMakeLists.txt, *.cpp.in, JSON -- markdown
            -- has a real grammar, so .md/.markdown use
            -- analysis_mode = 'symbols'/symbol_fts instead). Gives every
            -- tracked file SOME lexical searchability, not just the ones
            -- tree-sitter can parse. Rebuilt per file on every re-index
            -- (FileLineIndex.hpp's index_file_lines, same write site as
            -- symbol_current, clear-then-rewrite) rather than incremental.
            -- Parseable files are deliberately NOT duplicated here: symbol
            -- search already covers them. The blob-history trail
            -- keeps past versions -- this table is current-text-only
            -- by design.
            CREATE VIRTUAL TABLE file_line_fts USING fts5(
                file_id UNINDEXED,
                line_no UNINDEXED,
                text
            );
        )sql");
    }

    // ---- EXPORT/IMPORT: the document seam ----

    namespace
    {
        // The FTS5 table of `corpus` and its document columns in search_corpus_fields order.
        struct Fts5Corpus
        {
            std::string_view table;
            std::string_view columns;
        };

        [[nodiscard]] Fts5Corpus fts5_corpus(SearchCorpus corpus)
        {
            switch (corpus)
            {
            case SearchCorpus::Symbols:
                return {"symbol_fts", "symbol_id, name, qualified_name, signature, body"};
            case SearchCorpus::Memories:
                return {"memory_fts", "memory_id, title, body"};
            case SearchCorpus::Work:
                return {"work_fts", "owner_kind, owner_id, title, body"};
            case SearchCorpus::FileLines:
                return {"file_line_fts", "file_id, line_no, text"};
            }
            return {"symbol_fts", "symbol_id, name, qualified_name, signature, body"};
        }
    } // namespace

    bool Fts5SearchIndex::is_engine_table(std::string_view table) const
    {
        // The four corpus tables and FTS5's shadow tables (<name>_data, _idx, _content, _docsize, _config).
        static constexpr std::array<std::string_view, 5> kShadow{"data", "idx", "content", "docsize", "config"};
        for (const SearchCorpus corpus : kSearchCorpora)
        {
            const std::string_view name = fts5_corpus(corpus).table;
            if (table == name)
            {
                return true;
            }
            if (table.size() > name.size() + 1 && table.starts_with(name) && table[name.size()] == '_')
            {
                const std::string_view suffix = table.substr(name.size() + 1);
                for (const std::string_view s : kShadow)
                {
                    if (suffix == s)
                    {
                        return true;
                    }
                }
            }
        }
        return false;
    }

    std::expected<void, Error> Fts5SearchIndex::for_each_document(Database& db, SearchCorpus corpus, const SearchDocumentVisitor& visit)
    {
        const Fts5Corpus c = fts5_corpus(corpus);
        // rowid order = insertion order: the order equal bm25 scores come back in.
        auto stmt = Statement::create(db, "SELECT " + std::string(c.columns) + " FROM " + std::string(c.table) + " ORDER BY rowid");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        const int n = static_cast<int>(search_corpus_fields(corpus).size());
        while (true)
        {
            auto row = stmt->step();
            if (!row)
            {
                return std::unexpected(row.error());
            }
            if (!*row)
            {
                return {};
            }
            std::vector<std::string> fields;
            fields.reserve(static_cast<std::size_t>(n));
            for (int i = 0; i < n; ++i)
            {
                fields.push_back(stmt->column_text(i));
            }
            if (auto r = visit(std::move(fields)); !r)
            {
                return r;
            }
        }
    }

    std::expected<std::int64_t, Error> Fts5SearchIndex::count_documents(Database& db, SearchCorpus corpus)
    {
        auto stmt = Statement::create(db, "SELECT count(*) FROM " + std::string(fts5_corpus(corpus).table));
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        auto row = stmt->step();
        if (!row)
        {
            return std::unexpected(row.error());
        }
        return *row ? stmt->column_int64(0) : 0;
    }

    std::expected<void, Error> Fts5SearchIndex::clear_documents(Database& db, SearchCorpus corpus)
    {
        return db.execute("DELETE FROM " + std::string(fts5_corpus(corpus).table) + ";");
    }
} // namespace kaarne::Storage
