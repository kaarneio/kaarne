// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

#include "kaarne/Error.hpp"
#include "kaarne/Storage/Database.hpp"

#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace kaarne::Storage
{
    // Outcome of indexing one file — enough for the `index` MCP tool to
    // report back without a second round-trip to the database.
    struct IndexResult
    {
        std::int64_t repo_id{};
        std::int64_t file_id{};
        std::string blob_id;
        std::string language;      // "cpp" | "gdscript" | "" (unsupported — see analysis_mode)
        std::string analysis_mode; // "symbols" | "text" | "declarations" (IndexDepth::Declarations — partial, see index_file) | "binary" (IndexDepth::FullNoBinaryBytes, NUL byte: row, no bytes)
        std::string classification_why;
        bool parse_had_error{};
        std::size_t symbol_count{}; // rows written to symbol_current for this file
        bool was_cached{}; // true if this exact content, under the current toolchain, was already extracted — no re-parse happened
        // Non-empty = a row kept as missing at this path (a
        // file_kept record) was forgotten with its history because other content now sits there -- the notice text,
        // one line, for the caller to pass on (a job warning, the index(action="file") reply). Empty otherwise.
        std::string gave_way;
    };

    // The on-disk stat snapshot captured by a caller that
    // actually read `content` from the filesystem, stored on file_state so
    // a staleness CHECK costs a directory walk instead of a full
    // read-and-hash of every tracked file (headline #2's consequence,
    // fixed). `mtime` is the raw count of std::filesystem::file_time_type's
    // duration since its epoch — platform-specific on purpose: the same
    // machine that wrote it compares it, and a database moved across
    // platforms simply reads as "changed", which re-hashing then settles
    // (false-stale is safe, false-fresh is not). Callers MUST stat before
    // reading: a write landing between stat and read leaves an older mtime
    // next to newer content (reads as stale — safe); the reverse order
    // leaves a newer mtime next to older content (reads as fresh — the
    // silent-staleness bug this whole column exists to prevent).
    struct FileStat
    {
        std::int64_t mtime{};
        std::int64_t size{};
    };

    // How much of a
    // parsed file index_file persists.
    //   Full         — everything (today's behaviour; the default).
    //   Declarations — "partial": the file is parsed in memory exactly as in
    //                  Full, but only its declarations are stored: symbol/
    //                  symbol_occurrence/symbol_current/symbol_fts (FTS body
    //                  always empty), `contains` and `inherits` edges
    //                  and file_include rows.
    //                  NOT stored: the blob's bytes (the blob row exists
    //                  with byte_len and content NULL), calls/imports edges
    //                  (so no calls/imports dst_unresolved rows),
    //                  file_line_fts. file_state.analysis_mode =
    //                  'declarations'; mtime/size/line_count are still
    //                  written so staleness keeps working, and the
    //                  pending-embedding predicates (Embeddings.cpp) skip the
    //                  file's symbols. Only a code-grammar language
    //                  (LanguageSpec found and index_body_in_fts == false)
    //                  may be indexed this way — anything else is refused
    //                  before any write.
    //   FullNoBinaryBytes — what a read of a LOCAL
    //                  disk (the folder walk, a forced re-index) passes. Text and
    //                  code are Full. Content with a NUL byte gets a row (hash,
    //                  byte_len, mtime/size, analysis_mode = 'binary') and NO
    //                  stored bytes: the blob row has content NULL, nothing is
    //                  parsed, no lines are indexed. The disk is the copy; a later
    //                  Full store of the same bytes fills the blob. A caller that
    //                  holds the only copy (remote ingest, the MCP `index` tool's
    //                  content) uses Full.
    enum class IndexDepth
    {
        Full,
        Declarations,
        FullNoBinaryBytes,
    };

    // Parses `content` (when `language` is `"cpp"` or `"gdscript"`) and
    // persists everything: blob, file, file_state, symbol/
    // symbol_occurrence/symbol_current (the historical/current split), and
    // `contains` edges linking each symbol to its parent. `language` empty
    // means an unsupported file type — the file/blob rows are still
    // written (`analysis_mode = "text"`, `classification_why` says so
    // explicitly), no symbols are extracted.
    //
    // `repo_root_path` identifies (and, on first use, creates) the `repo`
    // row this file belongs to — see `repo_id`'s role in `symbol_id`'s
    // identity formula.
    //
    // `stat`: nullopt whenever `content` did not come from a stat-able
    // on-disk file (the MCP `index` tool's caller-provided content, remote
    // ingest's blob-side bytes) — stored as NULL, which staleness checks
    // treat as "unknown, requires a content hash to decide" rather than
    // fresh.
    //
    // `depth`: see IndexDepth above. The unchanged-content cache short-cut
    // is mode-aware: a file stored as 'declarations' re-indexed Full (or the
    // reverse) is always re-parsed and rewritten, never a cache hit.
    [[nodiscard]] std::expected<IndexResult, Error> index_file(
        Database& db,
        std::string_view repo_root_path,
        std::string_view repo_label,
        std::string_view path,
        std::string_view language,
        std::string_view content,
        std::optional<FileStat> stat = std::nullopt,
        IndexDepth depth = IndexDepth::Full);

    // The branch index_file takes for `content` at `depth` -- binary = FullNoBinaryBytes
    // and a NUL byte (a row without its bytes, nothing parsed); symbols = otherwise a grammar for `language` (also at
    // Declarations, NUL byte or not); text = the rest. index_file reads exactly this; so does rename_symbols' --measure.
    enum class IndexFileBranch
    {
        binary,
        symbols,
        text,
    };
    [[nodiscard]] IndexFileBranch index_file_branch(std::string_view language, std::string_view content, IndexDepth depth);
    // Whether index_file calls the SymbolCarryHook active for the file's repo (RenamePath.hpp) when the extraction
    // cache does not short-cut it: the symbols branch always (also when the file had no symbol: `before` empty), the
    // binary branch only when the file had symbols, the text branch never. index_file's two hook sites read this; a
    // caller that must know whether a re-index would reach the hook (--measure) reads it too.
    [[nodiscard]] bool index_file_calls_carry_hook(IndexFileBranch branch, bool file_had_symbols);

    struct TrackedFile
    {
        std::int64_t file_id{};
        std::string path;
        // The row's current content (file_state.blob_id; "" = the row has none) as
        // list_indexed_paths read it. nullopt = not read (a hand-made entry): the O1 job guard then compares the path
        // alone, as before.
        std::optional<std::string> blob_id;
    };

    // Every currently-tracked (file_id, path) pair for the repo rooted at
    // `repo_root_path`. Returns an empty list, not an error, if no repo with
    // that root_path has ever been indexed — used by index_directory to
    // detect deletions: a file present here but absent from a fresh
    // directory walk no longer exists on disk.
    [[nodiscard]] std::expected<std::vector<TrackedFile>, Error> list_indexed_paths(
        Database& db,
        std::string_view repo_root_path);

    // Read-only counterpart to the private find_or_create_repo used by
    // index_file/resolve_entity_ids — never creates a row. Returns nullopt,
    // not an error, for a root_path this database has never indexed (same
    // "absence is a normal answer, not a failure" convention as
    // list_indexed_paths above) — used by callers that want to SCOPE a
    // read by repo (search's `repo` argument) without
    // ever having the side effect of registering a repo just by asking
    // about it.
    [[nodiscard]] std::expected<std::optional<std::int64_t>, Error> find_repo_id(
        Database& db,
        std::string_view repo_root_path);

    // The repo a symbol currently lives in (symbol_current -> file.repo_id).
    // nullopt, not an error, for a symbol_id with no current row -- the same
    // "absence is a normal answer" convention as find_repo_id above. Used by
    // the graph tool's cross-repo disclosure.
    [[nodiscard]] std::expected<std::optional<std::int64_t>, Error> find_symbol_repo_id(
        Database& db,
        std::string_view symbol_id);

    // Retires a file that index_directory found deleted from disk: clears
    // its current-state rows (symbol_current, its `contains` edges, its
    // symbol_fts entries) without touching symbol/symbol_occurrence — the
    // historical record survives, the same way a rename already leaves the
    // old name's history intact — and
    // then removes the file/file_state bookkeeping rows themselves, so a
    // later list_indexed_paths() correctly stops listing it. Skipping that
    // second part was a real bug caught by re-running index_directory
    // twice against the same deletion: without it, an already-forgotten
    // file gets rediscovered and reported as "to remove" on every
    // subsequent call forever, even though there's nothing left to do.
    [[nodiscard]] std::expected<void, Error> forget_deleted_file(Database& db, std::int64_t file_id);
    // The same deletes inside the CALLER's open transaction (no BEGIN/COMMIT of its own), for a
    // writer that forgets a kept row and writes its replacement as one unit (index_file's give-way, and a move's give-way). Also removes the row's file_kept record explicitly, as forget_deleted_file does.
    [[nodiscard]] std::expected<void, Error> forget_deleted_file_in_transaction(Database& db, std::int64_t file_id);

    // Recomputes symbol_current.entity_id for every symbol in the repo
    // rooted at `repo_root_path`: a declaration and its definition — an
    // unambiguous pair, matched by qualified_name, one `field_declaration`
    // and one `function_definition`, in two different files — share a
    // deterministic entity_id. Everything else (no counterpart, or an
    // ambiguous group — overloads, multiple declarations sharing a
    // qualified_name) gets entity_id = NULL, left explicitly unresolved
    // rather than guessed at. qualified_name is the reliable join key,
    // signature_hash is not (0 of 82 real cross-file groups in Kaarne's own
    // source had identical signature text, since `strip_body` was never a
    // declarator-only extractor).
    //
    // Always recomputes every row for the repo from scratch rather than
    // patching incrementally — idempotent, and correct even if a group that
    // was ambiguous stops being so (or the reverse) between calls. Returns
    // the number of symbol_current rows given a (possibly unchanged)
    // entity_id — 0, not an error, for a repo that's never been indexed
    // (nothing to resolve), same convention as list_indexed_paths.
    [[nodiscard]] std::expected<std::size_t, Error> resolve_entity_ids(Database& db, std::string_view repo_root_path);

    // resolve_entity_ids' sibling: turns unresolved 'calls'
    // edges (edge.dst_symbol_id IS NULL, dst_unresolved holds the raw
    // callee text index_file wrote) into real ones, repo-scoped, same
    // clear-then-rederive contract. A matching ladder per unresolved
    // callee, first rung that finds exactly one candidate wins:
    //   1. Exact qualified match — callee text equals a callable symbol's
    //      qualified_name verbatim.
    //   2. Scope-walk suffix match — prepend the caller's own enclosing
    //      scopes outward (innermost first) and retry an exact match;
    //      first scope with exactly one hit resolves.
    //   3. Unique bare-name match — exactly one callable symbol in the
    //      repo has this bare name (no scope qualification at all). More
    //      than one candidate at ANY rung leaves the edge unresolved
    //      forever this pass, same ambiguity rule resolve_entity_ids
    //      already uses — no fabricated pick.
    // "Callable" here means the target kind is one whose own node carries
    // a real body (see LanguageSpec::callable_kinds across all 5
    // languages) — a bare declaration/prototype is never a resolution
    // target, which is also why there's no separate decl/def preference
    // step here the way resolve_entity_ids needs: a body-less prototype
    // was never a callable_kinds symbol in the first place, so every
    // resolved target already IS "where the code is."
    //
    // Writes edge.dst_symbol_id on the resolved historical row (the
    // dst_unresolved text stays, an honest record of what was actually
    // written at parse time) and upserts the matching edge_current row
    // with call_count = how many DISTINCT unresolved-edge rows (same src,
    // different callee spellings that all happened to resolve to the same
    // target) collapsed into this one resolved pair — stated plainly:
    // this is NOT a raw call-site count. index_file's own unresolved-edge
    // dedup already collapses repeated identical calls
    // to the same spelling within one function into a single row before
    // resolution ever runs, so call_count undercounts textually-identical
    // repeated calls — an accepted v1 simplification (owner: "v1 can be
    // simple, iterate later"), not a silent lie: it's real signal about
    // how many distinct forms/paths reach this edge, just not a literal
    // occurrence tally.
    [[nodiscard]] std::expected<std::size_t, Error> resolve_call_edges(Database& db, std::string_view repo_root_path);

    // resolve_call_edges' sibling for 'inherits' edges:
    // identical clear-then-rederive contract and the SAME 3-rung matching
    // ladder (CallResolve.cpp's resolve_one, shared verbatim — only the
    // valid-TARGET kind set differs), turning unresolved 'inherits' edges
    // (written at index time from a container symbol's base-class-clause
    // text — see TreeSitterParser.hpp's Symbol::base_names) into real
    // ones. C++-ONLY in v1: the target kind set is `class_specifier`/
    // `struct_specifier` (CallResolve.cpp's kInheritableKindsSql) since
    // GDScript's extends_statement doesn't write unresolved 'inherits'
    // edges yet (deferred). `edge_current.call_count` is reused as this edge kind's weight
    // too (almost always 1 — multiple inheritance from the SAME base
    // twice would be the only way to get 2, and C++ itself rejects that
    // as a duplicate base class), rather than adding a second,
    // differently-named column for what is structurally the same
    // "how many distinct spellings collapsed into this resolved pair"
    // concept resolve_call_edges' own header comment already explains.
    [[nodiscard]] std::expected<std::size_t, Error> resolve_inherits_edges(Database& db, std::string_view repo_root_path);

    // resolve_call_edges' sibling for 'imports' edges:
    // same clear-then-rederive contract and the SAME 3-rung matching
    // ladder (CallResolve.cpp's resolve_one), turning unresolved 'imports'
    // edges (written at index time from a top-level container symbol's
    // import_declaration text — see TreeSitterParser.hpp's
    // Symbol::import_targets) into real ones. Java-ONLY: the target kind
    // set is class/interface/enum/record/annotation_type_declaration
    // (CallResolve.cpp's kImportableKindsSql). Unlike calls/inherits, rung
    // 3 (unscoped bare-name match) is DISABLED for imports — a
    // package-qualified import must not resolve to an unrelated
    // same-named class in a different package just because it's the only
    // other match repo-wide; see resolve_one's own comment on
    // `allow_bare_name_fallback`. `edge_current.call_count` is reused as
    // this edge kind's weight too, same reasoning as resolve_inherits_edges'
    // own header comment.
    [[nodiscard]] std::expected<std::size_t, Error> resolve_import_edges(Database& db, std::string_view repo_root_path);

    // resolve_call_edges/_inherits/_imports
    // above are convenience wrappers that loop this SAME list, one file at
    // a time, entirely inside their own single function call; exposed
    // separately so a caller that wants each file's own chunk to be its
    // OWN WriteQueue::submit() job (Indexing/DirectoryIndexJob.cpp, so the
    // outer per-job "sqlite-write-hold" (WriteQueue.cpp, label at the
    // submit() call site) is bounded too, not just the inner
    // Storage::Transaction) can drive the identical per-file loop from
    // outside. Read-only (a plain SELECT, no Transaction) — every file
    // that currently has at least one symbol_current row in this repo,
    // i.e. exactly the population the old single-transaction
    // resolve_edges_of_kind's clear/select WHERE clauses used to range
    // over in one shot, just enumerated up front instead of implied.
    // Empty vector, not an error, for a repo that's never been indexed.
    [[nodiscard]] std::expected<std::vector<std::int64_t>, Error> list_symbol_file_ids(Database& db, std::string_view repo_root_path);

    // resolve_call_edges' per-file chunk: the SAME clear-then-
    // rederive contract and 3-rung matching ladder, but the clear (DELETE
    // FROM edge_current) and the select of unresolved historical rows are
    // both scoped to symbols belonging to `file_id` only — one bounded
    // Storage::Transaction per call, not one transaction for the whole
    // repo. Resolution TARGETS are still searched repo-wide (resolve_one's
    // own candidate queries are unchanged) — only which edges get
    // re-derived in THIS call is scoped, so a caller looping
    // list_symbol_file_ids and calling this once per id produces byte-
    // identical edge_current rows to one whole-repo resolve_call_edges
    // call (disjoint file scopes partition the same DELETE/SELECT
    // population resolve_call_edges' own single-transaction form used to
    // cover in one shot; a given (src,dst) pair's rows are always entirely
    // within one file's chunk, since src_symbol_id determines exactly one
    // file — no cross-chunk aggregation or upsert conflict is possible).
    // `file_id` not belonging to `repo_root_path`'s own repo is harmless:
    // the scoped queries simply match nothing, same as an empty file.
    [[nodiscard]] std::expected<std::size_t, Error> resolve_call_edges_for_file(
        Database& db, std::string_view repo_root_path, std::int64_t file_id);

    // resolve_inherits_edges' per-file chunk, same contract as
    // resolve_call_edges_for_file above.
    [[nodiscard]] std::expected<std::size_t, Error> resolve_inherits_edges_for_file(
        Database& db, std::string_view repo_root_path, std::int64_t file_id);

    // resolve_import_edges' per-file chunk, same contract as
    // resolve_call_edges_for_file above (rung 3 still disabled, same
    // allow_bare_name_fallback=false reasoning as resolve_import_edges).
    [[nodiscard]] std::expected<std::size_t, Error> resolve_import_edges_for_file(
        Database& db, std::string_view repo_root_path, std::int64_t file_id);
} // namespace kaarne::Storage
