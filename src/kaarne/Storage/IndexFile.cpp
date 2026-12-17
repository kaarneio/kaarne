// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Storage/SymbolStore.hpp"

#include "kaarne/Hash.hpp"
#include "kaarne/Parsing/Languages.hpp"
#include "kaarne/Parsing/TreeSitterParser.hpp"
#include "kaarne/Storage/FileLineIndex.hpp"
#include "kaarne/Storage/PathNormalize.hpp"
#include "kaarne/Storage/RenamePath.hpp" // The symbol carry of a rename job
#include "kaarne/Storage/SearchIndex.hpp"
#include "kaarne/Storage/Statement.hpp"
#include "kaarne/Storage/SymbolStoreInternal.hpp"
#include "kaarne/Storage/WorkspaceStore.hpp"

#include <algorithm>
#include <filesystem>
#include <optional>
#include <unordered_map>
#include <vector>

// Injected by CMakeLists.txt from the same GIT_TAG values used to fetch
// each grammar, so a version bump there automatically invalidates exactly
// the affected extraction-cache entries (see the extraction table and
// get_cached_extraction() below). Fallback definitions here only guard
// against a standalone build of this file that doesn't go through the real
// CMakeLists.txt target (e.g. an ad hoc verification check) — the real
// Kaarne target always gets the real values.
// Per-language grammar version fallbacks moved to Languages.cpp, the only
// TU that still references KAARNE_TS_CPP_GRAMMAR_VERSION/
// KAARNE_TS_GDSCRIPT_GRAMMAR_VERSION directly now that LanguageSpec carries
// its own `grammar_version` field (see this file's own index_file, below).
#ifndef KAARNE_TS_RUNTIME_VERSION
#define KAARNE_TS_RUNTIME_VERSION "unknown"
#endif
#ifndef KAARNE_EXTRACTOR_VERSION
#define KAARNE_EXTRACTOR_VERSION 1
#endif

namespace kaarne::Storage
{
    namespace
    {
        // Best-effort split of a callable's declarator/signature away from
        // its body, for `signature_hash` (this is what keeps `foo(int)`/`foo(double)` from
        // colliding into one symbol_id, and keeps a pure body edit from
        // changing symbol_id, only body_hash). Scans for the first `{` at
        // brace depth 0 relative to `text` and cuts there; a leaf
        // declaration with no body (e.g. `void f();`) has no such brace and
        // is returned whole. Known limitation, not solved here: this is a
        // character scan, not AST-aware — an unbalanced `{`/`}` inside a
        // string/char literal or raw string in the signature itself (rare
        // in a parameter list, but not impossible) would throw the depth
        // count off. Revisit with a real declarator-only slice if that ever
        // bites in practice.
        [[nodiscard]] std::string_view strip_body(std::string_view text)
        {
            int depth = 0;
            for (std::size_t i = 0; i < text.size(); ++i)
            {
                if (text[i] == '{')
                {
                    if (depth == 0)
                    {
                        return text.substr(0, i);
                    }
                    ++depth;
                }
                else if (text[i] == '}')
                {
                    --depth;
                }
            }
            return text;
        }

        // A symbol is "real" — persisted to symbol_current/FTS, eligible for
        // embedding — only when its kind is on the language's allow-list
        // AND it has a name. Both conditions matter independently: an
        // unnamed container (an anonymous namespace) has an indexable kind
        // but no name; a named comment can't happen, but plenty of
        // indexable-kind-adjacent nodes (an unnamed `declaration` from some
        // future grammar quirk) could. See LanguageSpec::indexable_kinds.
        [[nodiscard]] bool is_real_symbol(const Parsing::LanguageSpec& spec, const Parsing::Symbol& symbol)
        {
            if (symbol.name.empty())
            {
                return false;
            }
            for (const auto& kind : spec.indexable_kinds)
            {
                if (kind == symbol.kind)
                {
                    return true;
                }
            }
            return false;
        }

        // The repo row `index_file` writes into, and the id seed its symbol ids hash.
        struct IndexRepo
        {
            std::int64_t repo_id{};
            std::string seed; // repo.root_path of that row -- never the caller's argument when they differ
        };

        // The argument is the repo's id seed (root_path) or a
        // name of it. A row whose root_path IS the argument wins; then the repo-name resolver (live slug/key,
        // rename_map, legacy root_path), so a moved or renamed repo's old or new name finds that one row and
        // keeps its frozen seed; only when nothing answers is a row created, seeded by the argument.
        [[nodiscard]] std::expected<IndexRepo, Error> find_or_create_repo(
            Database& db,
            std::string_view root_path,
            std::string_view label)
        {
            auto existing = find_repo_by_seed_or_name(db, root_path);
            if (!existing)
            {
                return std::unexpected(existing.error());
            }
            if (*existing)
            {
                return IndexRepo{.repo_id = (*existing)->repo_id, .seed = std::move((*existing)->root_path)};
            }

            auto insert = Statement::create(
                db,
                "INSERT INTO repo (root_path, label) VALUES (?, ?) "
                "ON CONFLICT(root_path) DO NOTHING");
            if (!insert)
            {
                return std::unexpected(insert.error());
            }
            if (auto r = insert->bind(1, root_path); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = insert->bind(2, label); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = insert->step(); !r)
            {
                return std::unexpected(r.error());
            }

            auto select = Statement::create(db, "SELECT repo_id FROM repo WHERE root_path = ?");
            if (!select)
            {
                return std::unexpected(select.error());
            }
            if (auto r = select->bind(1, root_path); !r)
            {
                return std::unexpected(r.error());
            }
            auto row = select->step();
            if (!row)
            {
                return std::unexpected(row.error());
            }
            return IndexRepo{.repo_id = select->column_int64(0), .seed = std::string(root_path)};
        }

        [[nodiscard]] std::expected<std::int64_t, Error> find_or_create_file(
            Database& db,
            std::int64_t repo_id,
            std::string_view path)
        {
            auto insert = Statement::create(
                db,
                "INSERT INTO file (repo_id, path) VALUES (?, ?) "
                "ON CONFLICT(repo_id, path) DO NOTHING");
            if (!insert)
            {
                return std::unexpected(insert.error());
            }
            if (auto r = insert->bind(1, repo_id); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = insert->bind(2, path); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = insert->step(); !r)
            {
                return std::unexpected(r.error());
            }

            auto select = Statement::create(db, "SELECT file_id FROM file WHERE repo_id = ? AND path = ?");
            if (!select)
            {
                return std::unexpected(select.error());
            }
            if (auto r = select->bind(1, repo_id); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = select->bind(2, path); !r)
            {
                return std::unexpected(r.error());
            }
            auto row = select->step();
            if (!row)
            {
                return std::unexpected(row.error());
            }
            return select->column_int64(0);
        }

        // `store_content` false (IndexDepth::Declarations): the row is
        // written with byte_len = the real size and content NULL — the blob
        // row must exist (symbol_occurrence/symbol_current/file_state
        // reference it), its bytes are what partial indexing does not keep.
        // A later Full store of the same bytes fills it (the ON CONFLICT
        // below); a NULL never overwrites stored bytes.
        [[nodiscard]] std::expected<void, Error> upsert_blob(
            Database& db,
            std::string_view blob_id,
            std::string_view content,
            bool store_content)
        {
            auto stmt = Statement::create(
                db,
                "INSERT INTO blob (blob_id, byte_len, content) VALUES (?, ?, ?) "
                // content-addressed: same blob_id implies same bytes; a content-less (partial) row is filled, a filled row is left alone
                "ON CONFLICT(blob_id) DO UPDATE SET content = excluded.content "
                "WHERE blob.content IS NULL AND excluded.content IS NOT NULL");
            if (!stmt)
            {
                return std::unexpected(stmt.error());
            }
            if (auto r = stmt->bind(1, blob_id); !r)
            {
                return r;
            }
            if (auto r = stmt->bind(2, static_cast<std::int64_t>(content.size())); !r)
            {
                return r;
            }
            if (auto r = store_content ? stmt->bind(3, content) : stmt->bind_null(3); !r)
            {
                return r;
            }
            if (auto r = stmt->step(); !r)
            {
                return std::unexpected(r.error());
            }
            return {};
        }

        // lines of `content` -- the newline
        // count, +1 for a non-empty final line with no trailing newline
        // (so "a<NL>b" and "a<NL>b<NL>" are both 2, "" is 0). nullopt =
        // binary (any NUL byte): a line count of a binary blob would be an
        // invented number, so the column stays NULL -- never 0.
        [[nodiscard]] std::optional<std::int64_t> count_lines(std::string_view content)
        {
            if (content.find('\0') != std::string_view::npos)
            {
                return std::nullopt;
            }
            auto lines = static_cast<std::int64_t>(std::count(content.begin(), content.end(), '\n'));
            if (!content.empty() && content.back() != '\n')
            {
                ++lines;
            }
            return lines;
        }

        [[nodiscard]] std::expected<void, Error> upsert_file_state(
            Database& db,
            std::int64_t file_id,
            std::string_view blob_id,
            std::string_view language,
            std::string_view analysis_mode,
            std::string_view classification_why,
            bool parse_had_error,
            std::optional<FileStat> stat,
            std::string_view content)
        {
            // mtime/size overwritten to NULL on a stat-less re-index (not
            // COALESCEd from the old row): the old stat described the old
            // content — keeping it next to a new blob_id would be exactly
            // the false-fresh lie these columns exist to prevent.
            auto stmt = Statement::create(
                db,
                "INSERT INTO file_state (file_id, blob_id, language, analysis_mode, classification_why, parse_had_error, indexed_at, mtime, size, line_count) "
                "VALUES (?, ?, ?, ?, ?, ?, {NOW}, ?, ?, ?) "
                "ON CONFLICT(file_id) DO UPDATE SET "
                "blob_id = excluded.blob_id, language = excluded.language, analysis_mode = excluded.analysis_mode, "
                "classification_why = excluded.classification_why, parse_had_error = excluded.parse_had_error, "
                "indexed_at = excluded.indexed_at, mtime = excluded.mtime, size = excluded.size, "
                "line_count = excluded.line_count");
            if (!stmt)
            {
                return std::unexpected(stmt.error());
            }
            if (auto r = stmt->bind(1, file_id); !r)
            {
                return r;
            }
            if (auto r = stmt->bind(2, blob_id); !r)
            {
                return r;
            }
            if (auto r = stmt->bind(3, language); !r)
            {
                return r;
            }
            if (auto r = stmt->bind(4, analysis_mode); !r)
            {
                return r;
            }
            if (auto r = stmt->bind(5, classification_why); !r)
            {
                return r;
            }
            if (auto r = stmt->bind(6, static_cast<std::int64_t>(parse_had_error ? 1 : 0)); !r)
            {
                return r;
            }
            if (auto r = stat ? stmt->bind(7, stat->mtime) : stmt->bind_null(7); !r)
            {
                return r;
            }
            if (auto r = stat ? stmt->bind(8, stat->size) : stmt->bind_null(8); !r)
            {
                return r;
            }
            const auto line_count = count_lines(content);
            if (auto r = line_count ? stmt->bind(9, *line_count) : stmt->bind_null(9); !r)
            {
                return r;
            }
            if (auto r = stmt->step(); !r)
            {
                return std::unexpected(r.error());
            }

            // The append-only version trail, written
            // by the same code path in the same transaction as the
            // file_state upsert it shadows. Unconditional INSERT OR IGNORE
            // rather than "only when blob_id changed" — the (file_id,
            // blob_id) PK makes a re-index of unchanged content a no-op,
            // and a revert to earlier content deliberately does NOT get a
            // second row (the table answers "which versions has this file
            // had," not "the full edit sequence").
            auto history = Statement::create(
                db,
                "INSERT INTO file_blob_history (file_id, blob_id, observed_at) VALUES (?, ?, {NOW}) "
                "ON CONFLICT(file_id, blob_id) DO NOTHING");
            if (!history)
            {
                return std::unexpected(history.error());
            }
            if (auto r = history->bind(1, file_id); !r)
            {
                return r;
            }
            if (auto r = history->bind(2, blob_id); !r)
            {
                return r;
            }
            if (auto r = history->step(); !r)
            {
                return std::unexpected(r.error());
            }
            return {};
        }

        // The blob_id this file was indexed with last time, or nullopt if
        // it has never been indexed (no file_state row yet). Needed to tell
        // "this exact content, for this exact file, was already extracted
        // with the current toolchain" apart from "some file somewhere once
        // had this content" — the extraction cache is content-addressed
        // (keyed on blob_id alone), but symbol_current is file-scoped, so a
        // cache hit on content isn't enough by itself to skip writing rows
        // for *this* file_id unless this file already has them.
        //
        // The stored analysis_mode rides along ("" for NULL) so the
        // cache short-cut can refuse to treat a 'declarations' row as
        // satisfying a Full index of the same bytes (or the reverse) — the
        // rows each mode writes differ (bytes, edges), so same blob_id is
        // not "already reflects it".
        struct ExistingFileState
        {
            std::string blob_id;
            std::string analysis_mode;
        };

        [[nodiscard]] std::expected<std::optional<ExistingFileState>, Error> find_existing_file_blob_id(
            Database& db,
            std::int64_t file_id)
        {
            auto stmt = Statement::create(db, "SELECT blob_id, COALESCE(analysis_mode, '') FROM file_state WHERE file_id = ?");
            if (!stmt)
            {
                return std::unexpected(stmt.error());
            }
            if (auto r = stmt->bind(1, file_id); !r)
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
                return std::optional<ExistingFileState>{};
            }
            return std::optional<ExistingFileState>{ExistingFileState{.blob_id = stmt->column_text(0), .analysis_mode = stmt->column_text(1)}};
        }

        // Looks up whether (blob_id, language, runtime_version,
        // grammar_version, extractor_version) has already been extracted.
        // Returns the recorded `had_error` on a hit, nullopt on a miss —
        // nullopt is a real "no cache entry" signal (not conflated with
        // had_error=false), since either the content or the toolchain
        // versions differ from anything seen before.
        [[nodiscard]] std::expected<std::optional<bool>, Error> get_cached_extraction(
            Database& db,
            std::string_view blob_id,
            std::string_view language,
            std::string_view runtime_version,
            std::string_view grammar_version,
            int extractor_version)
        {
            auto stmt = Statement::create(
                db,
                "SELECT had_error FROM extraction "
                "WHERE blob_id = ? AND language = ? AND runtime_version = ? AND grammar_version = ? AND extractor_version = ?");
            if (!stmt)
            {
                return std::unexpected(stmt.error());
            }
            if (auto r = stmt->bind(1, blob_id); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = stmt->bind(2, language); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = stmt->bind(3, runtime_version); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = stmt->bind(4, grammar_version); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = stmt->bind(5, static_cast<std::int64_t>(extractor_version)); !r)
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
                return std::optional<bool>{};
            }
            return std::optional<bool>{stmt->column_int64(0) != 0};
        }

        [[nodiscard]] std::expected<void, Error> insert_extraction_record(
            Database& db,
            std::string_view blob_id,
            std::string_view language,
            std::string_view runtime_version,
            std::string_view grammar_version,
            int extractor_version,
            bool had_error,
            std::size_t symbol_count)
        {
            auto stmt = Statement::create(
                db,
                "INSERT INTO extraction (blob_id, language, runtime_version, grammar_version, extractor_version, had_error, symbol_count, extracted_at) "
                "VALUES (?, ?, ?, ?, ?, ?, ?, {NOW}) "
                "ON CONFLICT(blob_id, language, runtime_version, grammar_version, extractor_version) DO NOTHING");
            if (!stmt)
            {
                return std::unexpected(stmt.error());
            }
            if (auto r = stmt->bind(1, blob_id); !r)
            {
                return r;
            }
            if (auto r = stmt->bind(2, language); !r)
            {
                return r;
            }
            if (auto r = stmt->bind(3, runtime_version); !r)
            {
                return r;
            }
            if (auto r = stmt->bind(4, grammar_version); !r)
            {
                return r;
            }
            if (auto r = stmt->bind(5, static_cast<std::int64_t>(extractor_version)); !r)
            {
                return r;
            }
            if (auto r = stmt->bind(6, static_cast<std::int64_t>(had_error ? 1 : 0)); !r)
            {
                return r;
            }
            if (auto r = stmt->bind(7, static_cast<std::int64_t>(symbol_count)); !r)
            {
                return r;
            }
            if (auto r = stmt->step(); !r)
            {
                return std::unexpected(r.error());
            }
            return {};
        }

        [[nodiscard]] std::expected<std::size_t, Error> count_symbol_current_for_file(Database& db, std::int64_t file_id)
        {
            auto stmt = Statement::create(db, "SELECT COUNT(*) FROM symbol_current WHERE file_id = ?");
            if (!stmt)
            {
                return std::unexpected(stmt.error());
            }
            if (auto r = stmt->bind(1, file_id); !r)
            {
                return std::unexpected(r.error());
            }
            auto row = stmt->step();
            if (!row)
            {
                return std::unexpected(row.error());
            }
            return static_cast<std::size_t>(stmt->column_int64(0));
        }

        [[nodiscard]] std::expected<void, Error> insert_symbol_historical(
            Database& db,
            std::string_view symbol_id,
            std::int64_t repo_id,
            std::string_view path,
            std::string_view kind,
            std::string_view name,
            std::string_view qualified_name,
            std::string_view signature)
        {
            auto stmt = Statement::create(
                db,
                "INSERT INTO symbol (symbol_id, repo_id, path, kind, name, qualified_name, signature, first_seen_at) "
                "VALUES (?, ?, ?, ?, ?, ?, ?, {NOW}) "
                "ON CONFLICT(symbol_id) DO NOTHING"); // append-only: first_seen_at only set on genuine first sighting
            if (!stmt)
            {
                return std::unexpected(stmt.error());
            }
            if (auto r = stmt->bind(1, symbol_id); !r)
            {
                return r;
            }
            if (auto r = stmt->bind(2, repo_id); !r)
            {
                return r;
            }
            if (auto r = stmt->bind(3, path); !r)
            {
                return r;
            }
            if (auto r = stmt->bind(4, kind); !r)
            {
                return r;
            }
            if (auto r = stmt->bind(5, name); !r)
            {
                return r;
            }
            if (auto r = stmt->bind(6, qualified_name); !r)
            {
                return r;
            }
            if (auto r = stmt->bind(7, signature); !r)
            {
                return r;
            }
            if (auto r = stmt->step(); !r)
            {
                return std::unexpected(r.error());
            }
            return {};
        }

        [[nodiscard]] std::expected<void, Error> insert_symbol_occurrence(
            Database& db,
            std::string_view symbol_id,
            std::string_view blob_id,
            std::uint32_t start_line,
            std::uint32_t end_line,
            std::uint32_t start_byte,
            std::uint32_t end_byte,
            std::string_view body_hash)
        {
            auto stmt = Statement::create(
                db,
                "INSERT INTO symbol_occurrence (symbol_id, blob_id, start_line, end_line, start_byte, end_byte, body_hash, observed_at) "
                "VALUES (?, ?, ?, ?, ?, ?, ?, {NOW}) "
                "ON CONFLICT(symbol_id, blob_id) DO NOTHING"); // same symbol observed again in the same (unchanged) blob
            if (!stmt)
            {
                return std::unexpected(stmt.error());
            }
            if (auto r = stmt->bind(1, symbol_id); !r)
            {
                return r;
            }
            if (auto r = stmt->bind(2, blob_id); !r)
            {
                return r;
            }
            if (auto r = stmt->bind(3, static_cast<std::int64_t>(start_line)); !r)
            {
                return r;
            }
            if (auto r = stmt->bind(4, static_cast<std::int64_t>(end_line)); !r)
            {
                return r;
            }
            if (auto r = stmt->bind(5, static_cast<std::int64_t>(start_byte)); !r)
            {
                return r;
            }
            if (auto r = stmt->bind(6, static_cast<std::int64_t>(end_byte)); !r)
            {
                return r;
            }
            if (auto r = stmt->bind(7, body_hash); !r)
            {
                return r;
            }
            if (auto r = stmt->step(); !r)
            {
                return std::unexpected(r.error());
            }
            return {};
        }

        // A symbol id is minted from the path, but the `symbol` row it names TRAVELS with its file: move_file_row
        // rewrites symbol.path when a row moves (rename_path). So once a file has moved away, a different file
        // that later appears at the vacated path would hash to the very ids the moved file still owns. Without a check,
        // that new file would silently re-use them (the symbol insert is ON CONFLICT DO NOTHING): its occurrences would be
        // appended to the moved file's symbols (the moved file's version list then showing the other file's content),
        // a link to one file's function would show on the other's (crossed aliases), and when both rows were re-parsed in
        // one run the second insert into symbol_current would hit its primary key ("constraint failed").
        //
        // Rule: an id is this path's own when no symbol row holds it, or the row that holds it sits at this repo and
        // path. Otherwise the id is foreign and is re-minted as sha256(base, "moved-away", n) for n = 1, 2, ... until
        // the candidate is free or already this path's own. A file at a path no row ever left keeps exactly the id it
        // always had (the first lookup finds it free or its own). The re-mint is deterministic and stable: symbol rows
        // are never deleted, so a later parse of the same path walks the same sequence to the same id, and a file
        // moved back to its old path finds its original id there again.
        //
        // No cap on n, by design (a cap of 64 failed vacate/recreate cycles from the 63rd):
        // every step that continues has hit an existing symbol row of another (repo, path), and the candidates for
        // distinct n are distinct ids, so the walk ends within (number of symbol rows + 1) lookups even on a corrupt
        // database. Each step is one primary-key point read; `lookup` is prepared once per index_file call and reset
        // between reads.
        [[nodiscard]] std::expected<std::string, Error> resolve_own_symbol_id(std::optional<Statement>& lookup, Database& db,
                                                                              std::int64_t repo_id, std::string_view path,
                                                                              const std::string& base_id)
        {
            if (!lookup)
            {
                auto created = Statement::create(db, "SELECT repo_id, path FROM symbol WHERE symbol_id = ?");
                if (!created)
                {
                    return std::unexpected(created.error());
                }
                lookup.emplace(std::move(*created));
            }
            std::string candidate = base_id;
            for (std::uint64_t generation = 1;; ++generation)
            {
                if (auto r = lookup->bind(1, std::string_view(candidate)); !r)
                {
                    return std::unexpected(r.error());
                }
                auto row = lookup->step();
                if (!row)
                {
                    return std::unexpected(row.error());
                }
                const bool own = !*row || (lookup->column_int64(0) == repo_id && lookup->column_text(1) == path);
                // Reset at once, not only before the next read: the caller inserts into `symbol` next, and the
                // statement should not stay open on a row across that write.
                if (auto r = lookup->reset(); !r)
                {
                    return std::unexpected(r.error());
                }
                if (own)
                {
                    return candidate;
                }
                candidate = sha256_hex(join_fields({base_id, "moved-away", std::to_string(generation)}));
            }
        }

        [[nodiscard]] std::expected<void, Error> insert_symbol_current(
            Database& db,
            std::string_view symbol_id,
            std::int64_t file_id,
            std::string_view path,
            std::string_view kind,
            std::string_view name,
            std::string_view qualified_name,
            std::string_view signature,
            const std::string* parent_symbol_id, // nullptr for a top-level symbol
            std::uint32_t start_line,
            std::uint32_t end_line,
            std::uint32_t start_byte,
            std::uint32_t end_byte,
            std::string_view blob_id,
            std::string_view body_hash)
        {
            auto stmt = Statement::create(
                db,
                "INSERT INTO symbol_current "
                "(symbol_id, file_id, path, kind, name, qualified_name, signature, parent_symbol_id, "
                " start_line, end_line, start_byte, end_byte, blob_id, body_hash, updated_at) "
                "VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, {NOW})");
            if (!stmt)
            {
                return std::unexpected(stmt.error());
            }
            if (auto r = stmt->bind(1, symbol_id); !r)
            {
                return r;
            }
            if (auto r = stmt->bind(2, file_id); !r)
            {
                return r;
            }
            if (auto r = stmt->bind(3, path); !r)
            {
                return r;
            }
            if (auto r = stmt->bind(4, kind); !r)
            {
                return r;
            }
            if (auto r = stmt->bind(5, name); !r)
            {
                return r;
            }
            if (auto r = stmt->bind(6, qualified_name); !r)
            {
                return r;
            }
            if (auto r = stmt->bind(7, signature); !r)
            {
                return r;
            }
            if (parent_symbol_id != nullptr)
            {
                if (auto r = stmt->bind(8, *parent_symbol_id); !r)
                {
                    return r;
                }
            }
            else if (auto r = stmt->bind_null(8); !r)
            {
                return r;
            }
            if (auto r = stmt->bind(9, static_cast<std::int64_t>(start_line)); !r)
            {
                return r;
            }
            if (auto r = stmt->bind(10, static_cast<std::int64_t>(end_line)); !r)
            {
                return r;
            }
            if (auto r = stmt->bind(11, static_cast<std::int64_t>(start_byte)); !r)
            {
                return r;
            }
            if (auto r = stmt->bind(12, static_cast<std::int64_t>(end_byte)); !r)
            {
                return r;
            }
            if (auto r = stmt->bind(13, blob_id); !r)
            {
                return r;
            }
            if (auto r = stmt->bind(14, body_hash); !r)
            {
                return r;
            }
            if (auto r = stmt->step(); !r)
            {
                return std::unexpected(r.error());
            }
            return {};
        }

        // Populates the symbol corpus's search entry (SearchIndex; the
        // standalone `symbol_fts` index today — see Schema.cpp for why it's
        // standalone rather than external-content) — the search step reads
        // this, not `symbol_current` directly. `body` is
        // markdown-only, gated by the caller via
        // LanguageSpec::index_body_in_fts — every code-language call site
        // passes an empty string.
        [[nodiscard]] std::expected<void, Error> insert_symbol_fts(
            Database& db,
            std::string_view symbol_id,
            std::string_view name,
            std::string_view qualified_name,
            std::string_view signature,
            std::string_view body)
        {
            return search_index(db).index_symbol(
                db,
                SymbolSearchDocument{
                    .symbol_id = symbol_id,
                    .name = name,
                    .qualified_name = qualified_name,
                    .signature = signature,
                    .body = body,
                });
        }

        [[nodiscard]] std::expected<void, Error> insert_contains_edge(
            Database& db,
            std::string_view src_symbol_id,
            std::string_view dst_symbol_id)
        {
            auto historical = Statement::create(
                db,
                "INSERT INTO edge (src_symbol_id, dst_symbol_id, kind, first_seen_at) VALUES (?, ?, 'contains', {NOW}) "
                "ON CONFLICT(src_symbol_id, dst_symbol_id, kind) DO NOTHING");
            if (!historical)
            {
                return std::unexpected(historical.error());
            }
            if (auto r = historical->bind(1, src_symbol_id); !r)
            {
                return r;
            }
            if (auto r = historical->bind(2, dst_symbol_id); !r)
            {
                return r;
            }
            if (auto r = historical->step(); !r)
            {
                return std::unexpected(r.error());
            }

            auto current = Statement::create(
                db,
                "INSERT INTO edge_current (src_symbol_id, dst_symbol_id, kind) VALUES (?, ?, 'contains') "
                "ON CONFLICT(src_symbol_id, dst_symbol_id, kind) DO NOTHING");
            if (!current)
            {
                return std::unexpected(current.error());
            }
            if (auto r = current->bind(1, src_symbol_id); !r)
            {
                return r;
            }
            if (auto r = current->bind(2, dst_symbol_id); !r)
            {
                return r;
            }
            if (auto r = current->step(); !r)
            {
                return std::unexpected(r.error());
            }
            return {};
        }

        // Writes an UNRESOLVED 'calls' edge: historical
        // `edge` only, dst_symbol_id left NULL, dst_unresolved carries the
        // raw callee text the parser extracted. Deliberately never touches
        // edge_current — that table stays resolved-edges-only by
        // construction, and turning an
        // unresolved row into a real one is resolve_call_edges' job
        // entirely, not this function's. The conflict target names the
        // unique index from the v3->v4 migration (Schema.cpp) — re-running
        // index on unchanged content must not multiply edges, whether or
        // not resolve_call_edges has already filled in dst_symbol_id for
        // this exact (src, dst_unresolved) pair since the last index run
        // (dst_unresolved stays populated even after resolution, so the
        // conflict target still matches — a partial index scoped to only
        // dst_symbol_id IS NULL would stop guarding the row the instant it
        // resolved).
        [[nodiscard]] std::expected<void, Error> insert_unresolved_call_edge(
            Database& db,
            std::string_view src_symbol_id,
            std::string_view callee_text)
        {
            auto stmt = Statement::create(
                db,
                "INSERT INTO edge (src_symbol_id, dst_unresolved, kind, first_seen_at) VALUES (?, ?, 'calls', {NOW}) "
                "ON CONFLICT(src_symbol_id, dst_unresolved, kind) DO NOTHING");
            if (!stmt)
            {
                return std::unexpected(stmt.error());
            }
            if (auto r = stmt->bind(1, src_symbol_id); !r)
            {
                return r;
            }
            if (auto r = stmt->bind(2, callee_text); !r)
            {
                return r;
            }
            if (auto r = stmt->step(); !r)
            {
                return std::unexpected(r.error());
            }
            return {};
        }

        // insert_unresolved_call_edge's sibling for
        // 'inherits': same historical-only, dst_symbol_id-NULL shape, same
        // (src, dst_unresolved, kind) conflict target (the index is
        // already kind-generic — see edge_call_dedup's own comment), only
        // `kind` differs. A separate function rather than generalizing the
        // 'calls' one in place: the two write sites (a symbol's calls loop
        // vs. its base_names loop, both below) are independent enough that
        // sharing one function would need a `kind` parameter threaded
        // through a call site that has no other reason to know about
        // 'inherits' at all.
        [[nodiscard]] std::expected<void, Error> insert_unresolved_inherits_edge(
            Database& db,
            std::string_view src_symbol_id,
            std::string_view base_name)
        {
            auto stmt = Statement::create(
                db,
                "INSERT INTO edge (src_symbol_id, dst_unresolved, kind, first_seen_at) VALUES (?, ?, 'inherits', {NOW}) "
                "ON CONFLICT(src_symbol_id, dst_unresolved, kind) DO NOTHING");
            if (!stmt)
            {
                return std::unexpected(stmt.error());
            }
            if (auto r = stmt->bind(1, src_symbol_id); !r)
            {
                return r;
            }
            if (auto r = stmt->bind(2, base_name); !r)
            {
                return r;
            }
            if (auto r = stmt->step(); !r)
            {
                return std::unexpected(r.error());
            }
            return {};
        }

        // insert_unresolved_inherits_edge's sibling for
        // 'imports': same historical-only, dst_symbol_id-NULL shape, same
        // (src, dst_unresolved, kind) conflict target, only `kind` differs.
        [[nodiscard]] std::expected<void, Error> insert_unresolved_import_edge(
            Database& db,
            std::string_view src_symbol_id,
            std::string_view import_target)
        {
            auto stmt = Statement::create(
                db,
                "INSERT INTO edge (src_symbol_id, dst_unresolved, kind, first_seen_at) VALUES (?, ?, 'imports', {NOW}) "
                "ON CONFLICT(src_symbol_id, dst_unresolved, kind) DO NOTHING");
            if (!stmt)
            {
                return std::unexpected(stmt.error());
            }
            if (auto r = stmt->bind(1, src_symbol_id); !r)
            {
                return r;
            }
            if (auto r = stmt->bind(2, import_target); !r)
            {
                return r;
            }
            if (auto r = stmt->step(); !r)
            {
                return std::unexpected(r.error());
            }
            return {};
        }

        // A declarations-only (partial) file KEEPS its `inherits` edges
        // (one row per base class — cheap, answers "what derives from X";
        // written and resolved exactly as for a Full file). This ONE
        // constant gates both the inherits write loop in index_file and the
        // kind list delete_reference_edges_of_file clears, so reversing the
        // decision is a one-line flip. calls/imports are never kept.
        constexpr bool kDeclarationsKeepInheritsEdges = true;

        // A declarations-only file keeps NO calls/imports edges (and
        // no inherits edges if kDeclarationsKeepInheritsEdges is false),
        // historical rows included. The historical `edge` table is
        // otherwise append-only, but CallResolve's per-file pass re-derives
        // edge_current from EVERY historical row whose src is one of the
        // file's current symbols (CallResolve.cpp, "resolved or not,
        // re-derived fresh"), and a Full -> Declarations downgrade keeps the
        // same symbol_ids — so leaving those rows would resurrect the call
        // graph of a partial file on the next resolve pass. Scoped to the
        // file's symbol_current rows (symbol_current_file_id_idx, then the
        // edge_call_dedup prefix on src_symbol_id); `contains` rows and
        // edges whose DST is in this file (calls from Full code into it)
        // are untouched. No foreign key references edge.
        // A file's symbol_current rows as the rename job's pairing reads them (only read while a
        // rename job's SymbolCarryScope is active, so an ordinary index run pays nothing).
        [[nodiscard]] std::expected<std::vector<CarriedSymbol>, Error> carried_symbols_of_file(Database& db, std::int64_t file_id)
        {
            auto stmt = Statement::create(db, "SELECT symbol_id, kind, qualified_name, start_byte FROM symbol_current WHERE file_id = ?1");
            if (!stmt)
            {
                return std::unexpected(stmt.error());
            }
            if (auto r = stmt->bind(1, file_id); !r)
            {
                return std::unexpected(r.error());
            }
            std::vector<CarriedSymbol> out;
            while (true)
            {
                auto row = stmt->step();
                if (!row)
                {
                    return std::unexpected(row.error());
                }
                if (!*row)
                {
                    return out;
                }
                out.push_back(CarriedSymbol{.symbol_id = stmt->column_text(0),
                                            .kind = stmt->column_text(1),
                                            .qualified_name = stmt->column_text(2),
                                            .start_byte = stmt->column_int64(3)});
            }
        }

        [[nodiscard]] std::expected<void, Error> delete_reference_edges_of_file(Database& db, std::int64_t file_id)
        {
            auto stmt = Statement::create(
                db,
                kDeclarationsKeepInheritsEdges
                    ? "DELETE FROM edge WHERE kind IN ('calls', 'imports') AND src_symbol_id IN "
                      "(SELECT symbol_id FROM symbol_current WHERE file_id = ?)"
                    : "DELETE FROM edge WHERE kind IN ('calls', 'inherits', 'imports') AND src_symbol_id IN "
                      "(SELECT symbol_id FROM symbol_current WHERE file_id = ?)");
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

        // Every known file in this repo, keyed by a
        // normalized path so #include resolution can compare against it
        // without caring whether either side used '/' or '\' (the same
        // std::filesystem::path parses both on Windows) or carried a
        // '.' / '..' segment. `file.path` itself is left untouched — this
        // is a read-only lookup table built fresh per file indexed, not a
        // migration of stored data.
        [[nodiscard]] std::expected<std::unordered_map<std::string, std::int64_t>, Error> load_repo_file_paths(
            Database& db,
            std::int64_t repo_id)
        {
            auto stmt = Statement::create(db, "SELECT file_id, path FROM file WHERE repo_id = ?");
            if (!stmt)
            {
                return std::unexpected(stmt.error());
            }
            if (auto r = stmt->bind(1, repo_id); !r)
            {
                return std::unexpected(r.error());
            }

            std::unordered_map<std::string, std::int64_t> by_normalized_path;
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
                const std::int64_t candidate_file_id = stmt->column_int64(0);
                const std::string normalized =
                    std::filesystem::path(stmt->column_text(1)).lexically_normal().generic_string();
                by_normalized_path.emplace(normalized, candidate_file_id);
            }
            return by_normalized_path;
        }

        // Writes one file_include row: dst_file_id set when `include_text`
        // resolved to a real file in this repo, NULL (with include_text
        // still preserved) when it didn't — a system include, or a quoted
        // include naming a path outside this repo/not found. ON CONFLICT
        // DO NOTHING rather than an error: two identical #include lines in
        // one file (harmless, if unusual, real-world C++) would otherwise
        // collide on the (src_file_id, include_text) primary key.
        [[nodiscard]] std::expected<void, Error> insert_file_include(
            Database& db,
            std::int64_t src_file_id,
            std::optional<std::int64_t> dst_file_id,
            std::string_view include_text)
        {
            auto stmt = Statement::create(
                db,
                "INSERT INTO file_include (src_file_id, dst_file_id, include_text) VALUES (?, ?, ?) "
                "ON CONFLICT(src_file_id, include_text) DO NOTHING");
            if (!stmt)
            {
                return std::unexpected(stmt.error());
            }
            if (auto r = stmt->bind(1, src_file_id); !r)
            {
                return r;
            }
            if (dst_file_id)
            {
                if (auto r = stmt->bind(2, *dst_file_id); !r)
                {
                    return r;
                }
            }
            else if (auto r = stmt->bind_null(2); !r)
            {
                return r;
            }
            if (auto r = stmt->bind(3, include_text); !r)
            {
                return r;
            }
            if (auto r = stmt->step(); !r)
            {
                return std::unexpected(r.error());
            }
            return {};
        }

        // Resolves and writes every #include this file's
        // parse collected. Quoted includes (`"widget.hpp"`) try two
        // candidates, both normalized (see load_repo_file_paths): relative
        // to the INCLUDING file's own directory first (the common case,
        // and the one the C++ standard itself prioritizes for quoted
        // includes), then relative to the repo root (a project-root-
        // relative include some codebases use instead). System includes
        // (`<vector>`) are never resolved — there's no repo-relative
        // meaning for those, honestly left unresolved rather than guessed
        // at. Old rows for `src_file_id` are already gone by the time this
        // runs (clear_current_state, called before the caller's main
        // symbol loop) — every call here is a fresh INSERT, not a
        // replace-in-place.
        [[nodiscard]] std::expected<void, Error> resolve_and_insert_includes(
            Database& db,
            std::int64_t repo_id,
            std::int64_t src_file_id,
            std::string_view repo_root_path,
            std::string_view src_path,
            const std::vector<std::string>& include_targets)
        {
            if (include_targets.empty())
            {
                return {};
            }

            auto known_files = load_repo_file_paths(db, repo_id);
            if (!known_files)
            {
                return std::unexpected(known_files.error());
            }

            const std::filesystem::path including_dir = std::filesystem::path(src_path).parent_path();
            const std::filesystem::path repo_root(repo_root_path);

            for (const auto& raw_target : include_targets)
            {
                std::optional<std::int64_t> dst_file_id;

                const bool quoted = raw_target.size() >= 2 && raw_target.front() == '"' && raw_target.back() == '"';
                if (quoted)
                {
                    const std::string inner = raw_target.substr(1, raw_target.size() - 2);

                    // Godot's `res://` prefix means
                    // "relative to the project root," never relative to
                    // the including file — unlike C++'s quoted includes,
                    // which try including-file-relative FIRST. A GDScript
                    // repo's root IS the Godot project root (the
                    // repo-relative convention), so stripping the prefix
                    // and looking the rest up DIRECTLY is correct — no
                    // repo_root composition at all: `known_files` is
                    // already scoped to this one repo_id (load_repo_
                    // file_paths above), so its keys are already repo-
                    // relative paths with no prefix to add. repo_root_path
                    // itself is an OPAQUE "workspace/repo" identity slug
                    // (see this function's own comment above), never a
                    // real filesystem prefix to compose with `/` —
                    // composing it here would look up "test-repo/test-
                    // repo/scenes/Player.tscn" against a map keyed by
                    // "scenes/Player.tscn" and never match anything.
                    constexpr std::string_view kResPrefix = "res://";
                    std::unordered_map<std::string, std::int64_t>::const_iterator found;
                    if (inner.starts_with(kResPrefix))
                    {
                        const std::string relative_to_repo_root =
                            std::filesystem::path(inner.substr(kResPrefix.size())).lexically_normal().generic_string();
                        found = known_files->find(relative_to_repo_root);
                    }
                    else
                    {
                        const std::string relative_to_including_file =
                            (including_dir / inner).lexically_normal().generic_string();
                        found = known_files->find(relative_to_including_file);
                        if (found == known_files->end())
                        {
                            const std::string relative_to_repo_root = (repo_root / inner).lexically_normal().generic_string();
                            found = known_files->find(relative_to_repo_root);
                        }
                    }
                    if (found != known_files->end())
                    {
                        dst_file_id = found->second;
                    }
                }
                // else: system include (`<...>`) or an unrecognized shape —
                // both stay unresolved (dst_file_id nullopt), the former by
                // design, the latter defensively (the grammar's own
                // "path" field is always one of these two forms, but a raw
                // text compare doesn't need to trust that to stay correct).

                if (auto r = insert_file_include(db, src_file_id, dst_file_id, raw_target); !r)
                {
                    return std::unexpected(r.error());
                }
            }
            return {};
        }
    } // namespace

    IndexFileBranch index_file_branch(std::string_view language, std::string_view content, IndexDepth depth)
    {
        if (depth == IndexDepth::FullNoBinaryBytes && content.find('\0') != std::string_view::npos)
        {
            return IndexFileBranch::binary;
        }
        return Parsing::Languages::find_by_name(language).has_value() ? IndexFileBranch::symbols : IndexFileBranch::text;
    }

    bool index_file_calls_carry_hook(IndexFileBranch branch, bool file_had_symbols)
    {
        switch (branch)
        {
        case IndexFileBranch::symbols:
            return true;
        case IndexFileBranch::binary:
            return file_had_symbols;
        case IndexFileBranch::text:
            return false;
        }
        return false;
    }

    std::expected<IndexResult, Error> index_file(
        Database& db,
        std::string_view repo_root_path,
        std::string_view repo_label,
        std::string_view path,
        std::string_view language,
        std::string_view content,
        std::optional<FileStat> stat,
        IndexDepth depth)
    {
        const bool declarations = depth == IndexDepth::Declarations;
        // A walked binary file (NUL byte, the test count_lines uses) is a row without its bytes.
        // The branch is index_file_branch's (shared with rename_symbols' --measure).
        const IndexFileBranch branch = index_file_branch(language, content, depth);
        const bool binary_no_bytes = branch == IndexFileBranch::binary;

        // Refused BEFORE the transaction opens and before any row is
        // written. Declarations-only indexing is defined for code grammars
        // only — a text-mode file has no declarations, and a language that
        // indexes bodies into FTS (markdown) has nothing to keep once the
        // body is dropped.
        if (declarations)
        {
            const auto declarations_spec = Parsing::Languages::find_by_name(language);
            if (!declarations_spec || declarations_spec->index_body_in_fts)
            {
                return std::unexpected(Error{
                    .code = 0,
                    .message = "index_file: declarations mode needs a code grammar (language '" + std::string(language) +
                               "' has none, or indexes bodies) — " + std::string(path) + " not indexed"});
            }
        }

        // This sequence — repo/file/blob upserts,
        // clear_current_state's deletes across three tables, per-symbol
        // inserts into five tables, the extraction record, file_state —
        // previously autocommitted per statement. A crash mid-file left
        // symbol_current/FTS cleared with nothing written back; a
        // concurrent reader could observe that empty window; and every
        // statement paid its own WAL commit. `transaction` rolls back
        // automatically on any of the early `return std::unexpected(...)`
        // below (RAII, Database.hpp) — only the success path at the
        // bottom calls commit() explicitly.
        auto transaction = Transaction::begin(db);
        if (!transaction)
        {
            return std::unexpected(transaction.error());
        }

        // Normalized once here and used for every path-shaped write/hash
        // below instead of the raw `path` parameter — see normalize_path's
        // own comment for why. repo_root_path is deliberately left alone:
        // despite the name, it's frequently an opaque workspace/repo slug
        // rather than a real filesystem path (e.g. "main/storage",
        // "ws/blob-map-repo" in this file's own doctests) — running
        // filesystem-style normalization on it flips its "/" separators to
        // "\" on Windows and corrupts the identifier. The case-variant-path
        // bug this normalizes away concerns
        // `file.path`/`symbol.path`, never repo_root_path.
        const std::string normalized_path = normalize_path(path);

        auto index_repo = find_or_create_repo(db, repo_root_path, repo_label);
        if (!index_repo)
        {
            return std::unexpected(index_repo.error());
        }
        // Every id below is seeded by the ROW's root_path, never by the argument.
        const std::string seed = std::move(index_repo->seed);
        const std::optional<std::int64_t> repo_id = index_repo->repo_id;

        const std::string blob_id = sha256_hex(content);
        if (auto r = upsert_blob(db, blob_id, content, /*store_content=*/!declarations && !binary_no_bytes); !r)
        {
            return std::unexpected(r.error());
        }

        // A row kept as missing at this path (a file_kept record, schema 148). The content being indexed
        // is the evidence, the same bytes this call stores, so no file can change between the decision and the write:
        //   - equal to the kept row's own content: the file is back -- the record goes, the row is re-indexed
        //     as itself and keeps its history;
        //   - other content: the kept row GIVES WAY (a single-file writer's
        //     "give way"): it is forgotten with its history, as the tool forgot it before it kept
        //     missing rows, and this content gets a fresh row below -- one transaction with this write.
        // A live row (no record) is never affected.
        std::string gave_way;
        {
            auto kept = kept_row_at(db, *repo_id, normalized_path);
            if (!kept)
            {
                return std::unexpected(kept.error());
            }
            if (*kept && (*kept)->blob_id == blob_id)
            {
                if (auto r = clear_kept(db, (*kept)->file_id); !r)
                {
                    return std::unexpected(r.error());
                }
            }
            else if (*kept)
            {
                if (auto r = forget_deleted_file_in_transaction(db, (*kept)->file_id); !r)
                {
                    return std::unexpected(r.error());
                }
                gave_way = (*kept)->path + ": kept missing row forgotten (missing since " + (*kept)->kept_at +
                    ") -- other content now sits at its path; its history is removed, as before R3";
            }
        }

        auto file_id = find_or_create_file(db, *repo_id, normalized_path);
        if (!file_id)
        {
            return std::unexpected(file_id.error());
        }

        // Languages::find_by_name is the static
        // interface LanguageSpec exists to provide — a third language
        // means adding one entry to Languages::all(), not touching this
        // if-chain (there is no if-chain left to touch).
        const auto spec = Parsing::Languages::find_by_name(language);
        const bool supported = spec.has_value();
        // `declarations` implies `supported` (guarded at the top).
        const std::string analysis_mode = declarations ? "declarations" : binary_no_bytes ? "binary" : supported ? "symbols" : "text";
        std::string classification_why = supported
            ? "language recognized: " + std::string(language)
            : "unsupported file type — no grammar available; stored as plain text, not parsed for symbols";
        if (binary_no_bytes)
        {
            classification_why = "binary (NUL byte) — row with hash, size and stat; bytes not stored (the disk holds them), not parsed";
        }
        if (declarations)
        {
            classification_why = "partial (declarations only) — " + classification_why;
        }

        bool parse_had_error = false;
        std::size_t symbol_count = 0;      // rows actually persisted to symbol_current — see is_real_symbol below
        std::size_t total_nodes_seen = 0;  // every node the parser collected, real or not; 0 on a cache hit (no re-parse to count from)
        bool was_cached = false;

        if (binary_no_bytes)
        {
            // Nothing is parsed: whatever symbols an earlier text version of this path left go (a no-op for a new row).
            auto previous_symbol_ids = current_symbol_ids_of_file(db, *file_id);
            if (!previous_symbol_ids)
            {
                return std::unexpected(previous_symbol_ids.error());
            }
            // Under a rename job every old symbol of the file disappears unpaired (listed in its report).
            if (const SymbolCarryHook* carry = active_symbol_carry(*repo_id);
                carry != nullptr && index_file_calls_carry_hook(branch, !previous_symbol_ids->empty()))
            {
                auto before = carried_symbols_of_file(db, *file_id);
                if (!before)
                {
                    return std::unexpected(before.error());
                }
                if (auto r = (*carry)(db, SymbolCarryFile{.repo_id = *repo_id, .file_id = *file_id, .path = normalized_path, .before = std::move(*before)}); !r)
                {
                    return std::unexpected(r.error());
                }
            }
            if (auto r = clear_current_state(db, *file_id); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = remove_vectors_of_gone_symbols(db, *previous_symbol_ids); !r)
            {
                return std::unexpected(r.error());
            }
        }
        else if (branch == IndexFileBranch::symbols) // == `supported` here (binary handled above)
        {
            const std::string grammar_version(spec->grammar_version);
            constexpr std::string_view runtime_version = KAARNE_TS_RUNTIME_VERSION;
            constexpr int extractor_version = KAARNE_EXTRACTOR_VERSION;

            auto existing_blob_id = find_existing_file_blob_id(db, *file_id);
            if (!existing_blob_id)
            {
                return std::unexpected(existing_blob_id.error());
            }

            auto cached_had_error = get_cached_extraction(db, blob_id, language, runtime_version, grammar_version, extractor_version);
            if (!cached_had_error)
            {
                return std::unexpected(cached_had_error.error());
            }

            // A cache hit needs BOTH: an extraction record for this exact
            // content under the current toolchain (proves re-parsing would
            // reproduce the same result), AND this exact file already
            // carrying that content (proves symbol_current already
            // reflects it). `extraction` is content-addressed, not
            // file-scoped, so the first check alone isn't enough — some
            // *other* file could share this content while this file_id's
            // symbol_current rows are still stale, absent, or belong to
            // different (older) content.
            //
            // AND the stored rows were written at the same depth —
            // a 'declarations' row has no bytes and no edges, so it never
            // satisfies a Full index of the same content (upgrade), and a
            // Full row's edges/lines must go when Declarations is asked
            // for (downgrade). Compared as declarations-vs-not (not strict
            // string equality) so a Full index meets exactly the cache
            // behaviour it always had for every earlier stored mode
            // ('symbols', 'text', NULL).
            const bool existing_is_declarations =
                existing_blob_id->has_value() && (*existing_blob_id)->analysis_mode == "declarations";
            const bool cache_hit = cached_had_error->has_value() && existing_blob_id->has_value() &&
                                   (*existing_blob_id)->blob_id == blob_id && existing_is_declarations == declarations;

            if (cache_hit)
            {
                was_cached = true;
                parse_had_error = **cached_had_error;
                auto count = count_symbol_current_for_file(db, *file_id);
                if (!count)
                {
                    return std::unexpected(count.error());
                }
                symbol_count = *count;
            }
            else
            {
                auto parser = Parsing::Parser::create(*spec);
                if (!parser)
                {
                    return std::unexpected(parser.error());
                }

                auto result = parser->parse_symbols(content);
                if (!result)
                {
                    return std::unexpected(result.error());
                }
                parse_had_error = result->has_error;

                // The OLD current symbols' reference edges (a Full ->
                // Declarations downgrade) — must run before
                // clear_current_state empties symbol_current.
                if (declarations)
                {
                    if (auto r = delete_reference_edges_of_file(db, *file_id); !r)
                    {
                        return std::unexpected(r.error());
                    }
                }

                // Read before the clear below empties symbol_current.
                auto previous_symbol_ids = current_symbol_ids_of_file(db, *file_id);
                if (!previous_symbol_ids)
                {
                    return std::unexpected(previous_symbol_ids.error());
                }

                // Under a rename job's scope, the file's symbols before (read here, before the
                // clear) and after (collected below) go to its pairing hook inside this same transaction.
                const SymbolCarryHook* carry =
                    index_file_calls_carry_hook(branch, !previous_symbol_ids->empty()) ? active_symbol_carry(*repo_id) : nullptr;
                std::optional<SymbolCarryFile> carry_file;
                if (carry != nullptr)
                {
                    auto before = carried_symbols_of_file(db, *file_id);
                    if (!before)
                    {
                        return std::unexpected(before.error());
                    }
                    carry_file = SymbolCarryFile{.repo_id = *repo_id, .file_id = *file_id, .path = normalized_path, .before = std::move(*before)};
                }

                if (auto r = clear_current_state(db, *file_id); !r)
                {
                    return std::unexpected(r.error());
                }

                // Parents always precede their children in `result->symbols`
                // (collect_symbols' own recursion invariant — see
                // TreeSitterParser.cpp), so `symbol_ids[i]` is always already
                // populated by the time a later symbol needs it as a parent.
                std::vector<std::string> symbol_ids;
                symbol_ids.reserve(result->symbols.size());

                // Collected across ALL of result->symbols,
                // not just the ones the loop below treats as real:
                // preproc_include is neither in cpp_indexable_kinds nor
                // ever a parent anchor (see is_real_symbol/is_parent_anchor
                // above), so it hits the loop's own early `continue`
                // before reaching any of that "real" code — this is the
                // only place include_target ever gets read.
                std::vector<std::string> include_targets;

                // Selectivity: most collected nodes are noise — a
                // comment, a #include, a GDScript directive — worth
                // recording that they exist but not worth a
                // symbol_current/FTS/embedding row of their own (see
                // is_real_symbol). But a node that ISN'T real can still be
                // some other symbol's `parent_index` — an anonymous C++
                // namespace, or GDScript's synthesized `gdscript_file` root
                // when the file has no `class_name` statement — and
                // symbol_current.parent_symbol_id is a foreign key into the
                // HISTORICAL `symbol` table, so that parent's historical
                // row must exist regardless of whether it's real itself.
                // This pass finds every such "anchor" up front, one linear
                // scan, so the main loop below never has to guess.
                std::vector<bool> is_parent_anchor(result->symbols.size(), false);
                for (const auto& symbol : result->symbols)
                {
                    if (symbol.parent_index)
                    {
                        is_parent_anchor[*symbol.parent_index] = true;
                    }
                }

                // symbol_id normally omits position (start_byte) so a pure
                // whitespace/reordering edit doesn't multiply history — but
                // that's only safe when (qualified_name, kind,
                // signature_hash) is otherwise unique within this file.
                // It happens in three genuinely different shapes that
                // all reduce to the same root cause: two blank comments
                // under the same parent (name="", identical text); a
                // reopened container with byte-identical header text
                // (`impl Foo { ... }` split across two blocks — common
                // Rust idiom, C++ namespace-reopening is the same latent
                // shape); and two #[cfg(...)]-gated `macro_rules!` with
                // the same name for mutually-exclusive build
                // configurations (tree-sitter parses both branches'
                // text as ordinary siblings — Kaarne doesn't evaluate cfg
                // any more than the C++ path evaluates #ifdef). No
                // per-kind allow-list can anticipate every shape this
                // takes, so the general fix is a duplicate TALLY, not a
                // kind check: precompute every symbol's own
                // (signature/signature_hash) up front, count how many
                // symbols in this FILE share the same (qualified_name,
                // kind, signature_hash) triple, and disambiguate by
                // start_byte only for symbols whose triple isn't unique —
                // the exact and only symbols where skipping position would
                // actually collide. Scoped to one file's own parse result
                // is sufficient: symbol_id already folds in `path`, so two
                // symbols can only ever collide if they came from the same
                // file's own result vector.
                std::vector<std::string> signatures(result->symbols.size());
                std::vector<std::string> signature_hashes(result->symbols.size());
                std::unordered_map<std::string, int> base_key_counts;
                for (std::size_t i = 0; i < result->symbols.size(); ++i)
                {
                    const auto& symbol = result->symbols[i];
                    signatures[i] = strip_body(symbol.text);
                    signature_hashes[i] = sha256_hex(signatures[i]);
                    const std::string base_key = join_fields({symbol.qualified_name, symbol.kind, signature_hashes[i]});
                    ++base_key_counts[base_key];
                }

                // One prepared lookup for the whole file (resolve_own_symbol_id).
                std::optional<Statement> own_id_lookup;
                for (std::size_t symbol_index = 0; symbol_index < result->symbols.size(); ++symbol_index)
                {
                    const auto& symbol = result->symbols[symbol_index];

                    if (symbol.include_target)
                    {
                        include_targets.push_back(*symbol.include_target);
                    }
                    // GDScript's preload()/load() ride
                    // symbol.calls' own CallSite::include_target (a call,
                    // not a top-level directive — see its own comment for
                    // why it can't live on Symbol::include_target like
                    // C++'s #include does). Same flat list, same downstream
                    // resolve_and_insert_includes call — one file's every
                    // include, whatever shape produced it.
                    for (const auto& call : symbol.calls)
                    {
                        if (call.include_target)
                        {
                            include_targets.push_back(*call.include_target);
                        }
                    }

                    // Declarator+params with the body cut off (e.g.
                    // "handle_index_tool(const nlohmann::json& arguments)"),
                    // useful for search/display without exposing the whole
                    // function body — precomputed above alongside every
                    // other symbol's, so the duplicate tally could see the
                    // whole file before this loop commits to any one
                    // symbol's disambiguation.
                    const std::string& signature = signatures[symbol_index];
                    const std::string& signature_hash = signature_hashes[symbol_index];

                    // Disambiguate by position ONLY when this symbol's own
                    // (qualified_name, kind, signature_hash) triple isn't
                    // unique within this file (see the tally above for the
                    // three shapes this can take — two blank
                    // comments, a reopened impl block, a #[cfg]-gated
                    // macro). Every symbol with a unique triple keeps
                    // exactly the move-stable symbol_id this always had:
                    // whitespace/reordering edits still don't change it.
                    const std::string base_key = join_fields({symbol.qualified_name, symbol.kind, signature_hash});
                    const bool needs_position_disambiguation = base_key_counts.at(base_key) > 1;
                    // repo_root_path, not *repo_id: `repo_id` is a
                    // per-database autoincrement integer — two different
                    // Kaarne databases indexing the same repo would assign
                    // it different values, so a symbol_id built from it
                    // could never be compared across databases
                    // ("identifiers are not portable"). root_path is
                    // stable content, not row order — folding it in
                    // directly makes symbol_id portable for free.
                    const std::string base_symbol_id = sha256_hex(join_fields({
                        seed,
                        normalized_path,
                        symbol.qualified_name,
                        symbol.kind,
                        signature_hash,
                        needs_position_disambiguation ? std::string_view(std::to_string(symbol.start_byte)) : std::string_view{},
                    }));
                    // The id hashes the path, but a row that moved away from this path took its symbol rows with it:
                    // such an id is foreign here and is re-minted (see
                    // resolve_own_symbol_id). Everything below (parent ids, edges, FTS, carry pairing) uses the
                    // resolved id through symbol_ids[].
                    auto own_symbol_id = resolve_own_symbol_id(own_id_lookup, db, *repo_id, normalized_path, base_symbol_id);
                    if (!own_symbol_id)
                    {
                        return std::unexpected(own_symbol_id.error());
                    }
                    const std::string symbol_id = std::move(*own_symbol_id);
                    const std::string body_hash = sha256_hex(symbol.text);
                    symbol_ids.push_back(symbol_id);

                    // A symbol is either genuinely real (persisted
                    // everywhere: historical, current, FTS, eligible for
                    // embedding) or, failing that, still historically
                    // persisted if something depends on it existing as a
                    // parent anchor — see is_parent_anchor above. Anything
                    // else (a comment with no children of its own, an
                    // unnamed leaf) is pure noise: not written anywhere.
                    const bool real = is_real_symbol(*spec, symbol);
                    if (!real && !is_parent_anchor[symbol_index])
                    {
                        continue;
                    }

                    if (auto r = insert_symbol_historical(db, symbol_id, *repo_id, normalized_path, symbol.kind, symbol.name, symbol.qualified_name, signature); !r)
                    {
                        return std::unexpected(r.error());
                    }
                    if (auto r = insert_symbol_occurrence(db, symbol_id, blob_id, symbol.start_line, symbol.end_line, symbol.start_byte, symbol.end_byte, body_hash); !r)
                    {
                        return std::unexpected(r.error());
                    }

                    if (!real)
                    {
                        // A parent anchor that isn't itself a real symbol
                        // (an anonymous namespace, an unnamed
                        // gdscript_file root) — historically persisted
                        // above so its children's parent_symbol_id foreign
                        // key resolves, but it gets no symbol_current/FTS
                        // row and no containment edge of its own.
                        continue;
                    }

                    const std::string* parent_symbol_id = symbol.parent_index ? &symbol_ids[*symbol.parent_index] : nullptr;
                    if (auto r = insert_symbol_current(db, symbol_id, *file_id, normalized_path, symbol.kind, symbol.name, symbol.qualified_name, signature, parent_symbol_id, symbol.start_line, symbol.end_line, symbol.start_byte, symbol.end_byte, blob_id, body_hash); !r)
                    {
                        return std::unexpected(r.error());
                    }
                    if (carry_file)
                    {
                        carry_file->after.push_back(CarriedSymbol{.symbol_id = symbol_id,
                                                                  .kind = symbol.kind,
                                                                  .qualified_name = symbol.qualified_name,
                                                                  .start_byte = static_cast<std::int64_t>(symbol.start_byte)});
                    }
                    // Body text only for an index_body_in_fts language
                    // (markdown) — never in declarations mode (which also
                    // refuses such languages up front; belt and braces).
                    const bool fts_body = spec->index_body_in_fts && !declarations;
                    if (auto r = insert_symbol_fts(db, symbol_id, symbol.name, symbol.qualified_name, signature, fts_body ? std::string_view(symbol.text) : std::string_view{}); !r)
                    {
                        return std::unexpected(r.error());
                    }

                    if (parent_symbol_id != nullptr)
                    {
                        if (auto r = insert_contains_edge(db, *parent_symbol_id, symbol_id); !r)
                        {
                            return std::unexpected(r.error());
                        }
                    }

                    // A declarations-only file writes no calls/imports edges,
                    // so no calls/imports dst_unresolved row exists for
                    // CallResolve to see; its inherits edges follow the
                    // Full path exactly (kDeclarationsKeepInheritsEdges).
                    // contains edges (above) are always written. Edges INTO
                    // this file's symbols from Full files still resolve
                    // (they target symbol_current repo-wide).
                    const bool write_calls_edges = !declarations;
                    const bool write_inherits_edges = !declarations || kDeclarationsKeepInheritsEdges;
                    const bool write_imports_edges = !declarations;

                    // Every call site the parser collected
                    // for this symbol becomes an unresolved 'calls' edge,
                    // src always this symbol (calls only ever get
                    // collected for callable_kinds symbols, which are
                    // always real per is_real_symbol, so `symbol_id` here
                    // is always a genuine symbol_current row's own id).
                    // Resolution — turning `callee_text` into a real
                    // dst_symbol_id — is resolve_call_edges' job, a
                    // separate repo-scoped pass, not this one.
                    if (write_calls_edges)
                    {
                        for (const auto& call : symbol.calls)
                        {
                            if (auto r = insert_unresolved_call_edge(db, symbol_id, call.callee_text); !r)
                            {
                                return std::unexpected(r.error());
                            }
                        }
                    }

                    // Same shape as the calls loop just
                    // above: every base name the parser collected for this
                    // container symbol becomes an unresolved 'inherits'
                    // edge, src always this symbol. Resolution is
                    // resolve_inherits_edges' job (CallResolve.cpp), a
                    // separate repo-scoped pass, not this one.
                    if (write_inherits_edges)
                    {
                        for (const auto& base_name : symbol.base_names)
                        {
                            if (auto r = insert_unresolved_inherits_edge(db, symbol_id, base_name); !r)
                            {
                                return std::unexpected(r.error());
                            }
                        }
                    }

                    // Same shape as the base_names loop
                    // just above: every non-wildcard import the parser
                    // attached to this TOP-LEVEL container symbol becomes
                    // an unresolved 'imports' edge, src always this symbol.
                    // Resolution is resolve_import_edges' job
                    // (CallResolve.cpp), a separate repo-scoped pass.
                    if (write_imports_edges)
                    {
                        for (const auto& import_target : symbol.import_targets)
                        {
                            if (auto r = insert_unresolved_import_edge(db, symbol_id, import_target); !r)
                            {
                                return std::unexpected(r.error());
                            }
                        }
                    }

                    ++symbol_count;
                }

                // Every new row is written, so whatever is missing now is gone.
                if (auto r = remove_vectors_of_gone_symbols(db, *previous_symbol_ids); !r)
                {
                    return std::unexpected(r.error());
                }

                if (carry_file)
                {
                    if (auto r = (*carry)(db, *carry_file); !r)
                    {
                        return std::unexpected(r.error());
                    }
                }

                // And the NEW current symbols' — a symbol that was not
                // current just before (removed in an earlier Full edit, now
                // back) may still own historical reference rows from that
                // earlier Full era.
                if (declarations)
                {
                    if (auto r = delete_reference_edges_of_file(db, *file_id); !r)
                    {
                        return std::unexpected(r.error());
                    }
                }

                if (auto r = resolve_and_insert_includes(db, *repo_id, *file_id, seed, normalized_path, include_targets); !r)
                {
                    return std::unexpected(r.error());
                }

                total_nodes_seen = result->symbols.size();

                if (auto r = insert_extraction_record(db, blob_id, language, runtime_version, grammar_version, extractor_version, parse_had_error, symbol_count); !r)
                {
                    return std::unexpected(r.error());
                }
            }
        }

        // Honest about selectivity, not silent — a file that yielded 900
        // parsed nodes and 40 real symbols should say so. Only meaningful right
        // after a fresh parse: a cache hit doesn't re-parse, so there's no
        // total_nodes_seen to report without defeating the point of the
        // cache.
        if (total_nodes_seen > 0)
        {
            classification_why += " (" + std::to_string(total_nodes_seen) + " node(s) parsed, " + std::to_string(symbol_count) +
                                  " persisted as symbol(s))";
        }

        // A text-mode file (no grammar — CMakeLists.txt,
        // *.cpp.in, markdown, JSON) gets its lines indexed for lexical
        // search since symbol extraction never runs for it at all. A
        // parseable file gets its OWN old line rows cleared instead
        // (idempotent no-op the first time; matters if a file that used to
        // be text-mode became parseable — a grammar was added, or its
        // language was reclassified — so no stale rows outlive its
        // current analysis_mode).
        if (analysis_mode == "text")
        {
            if (auto r = index_file_lines(db, *file_id, content); !r)
            {
                return std::unexpected(r.error());
            }
        }
        else if (auto r = forget_file_lines(db, *file_id); !r)
        {
            return std::unexpected(r.error());
        }

        if (auto r = upsert_file_state(db, *file_id, blob_id, language, analysis_mode, classification_why, parse_had_error, stat, content); !r)
        {
            return std::unexpected(r.error());
        }

        if (auto r = transaction->commit(); !r)
        {
            return std::unexpected(r.error());
        }

        return IndexResult{
            .repo_id = *repo_id,
            .file_id = *file_id,
            .blob_id = blob_id,
            .language = std::string(language),
            .analysis_mode = analysis_mode,
            .classification_why = classification_why,
            .parse_had_error = parse_had_error,
            .symbol_count = symbol_count,
            .was_cached = was_cached,
            .gave_way = std::move(gave_way),
        };
    }
} // namespace kaarne::Storage
