// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// The job kind "rename_symbols": the qualified names of the
// symbols change (namespace Oldname -> kaarne) in files that do NOT move
// inside their repos. A symbol id hashes the qualified name
// (IndexFile.cpp, symbol_id), so the next index of such a file gives every
// renamed symbol a new id; outside a rename job nothing pairs them, and a
// memory_link / work_link to the old id stops resolving.
//
// One job over MANY repos (the repos rooted inside src/Oldname): one
// dry run, one confirmation, one database copy, one report. The earlier pieces
// are reused unchanged: pair_symbols, the SymbolCarryScope index_file
// honours, the rename_map rows of kind symbol_id and the readers that
// follow them (memories_for_target, list_tasks' target filter, walk_graph,
// and list_backlinks / backlink_counts).
//
//   dry run  read-only, SQL + a hash of each file on disk: per repo the
//            files (missing / changed on disk), the current symbols, how
//            many the map renames (= expectedCount), the groups that pair
//            by position, the collisions, the links to renamed symbols,
//            `alreadyNew` (below), and the repos NOT in the job that still
//            hold symbols the map renames. `blocking` lists what refuses.
//   PREPARE  confirm(expectedCount): the repos are held (no index run, no
//            auto-repair, no `index action="file"` touches them), so their
//            old ids survive the commit; the job stops at 'prepared'.
//   (the commit lands; move_root re-roots the repos)
//   APPLY    resume: check_root (refuses, writing nothing, when a repo with
//            rows has none of its files under its local root) -> check_window
//            (refuses, writing nothing, when alreadyNew > 0) -> reindex (each
//            file whose content on disk differs from its stored blob, under
//            the carry scope: its old and new symbols pair inside the
//            file's own index_file transaction) -> resolve (each repo's
//            entity and edge pass) -> symbol_report.
//
// `alreadyNew`: a current symbol whose name the REVERSED map changes (it is
// spelled the new way), that no rename_map pair leads to, while a
// non-current history row of the same repo, path and kind holds the old
// spelling. That is what an ordinary index of a renamed file leaves behind
// (the old ids gone unpaired). The first cut has no recovery mode
// (choice 2): the job refuses; restore from the job's copy and
// repeat.
//
// Unpaired symbols are listed and left unpaired, never guessed (choice 3).
//
// params_json: {"repos": ["<workspace/repo>", ...], "qualifiedNameMap": {"Oldname::": "kaarne::", ...}}

#include "kaarne/Error.hpp"
#include "kaarne/Storage/Database.hpp"
#include "kaarne/Storage/JobStore.hpp"
#include "kaarne/Storage/RenamePath.hpp"
#include "kaarne/Storage/SymbolStore.hpp" // IndexDepth

#include <cstdint>
#include <expected>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace kaarne::Storage
{
    inline constexpr std::string_view kRenameSymbolsKind = "rename_symbols";
    // File rows looked at per batch of the reindex phase (the changed ones among them are re-indexed).
    inline constexpr int kRenameSymbolsReindexBatch = 25;
    // At most this many rows of each list in a report (the counts stay whole).
    inline constexpr std::size_t kRenameSymbolsListed = 500;

    using QualifiedNameMap = std::vector<std::pair<std::string, std::string>>;

    struct RenameSymbolsParams
    {
        std::vector<std::string> repos; // "workspace/repo" (repo.root_path), in the order given
        QualifiedNameMap qualified_name_map;
    };

    [[nodiscard]] std::string rename_symbols_params_json(const RenameSymbolsParams& params);
    // Refuses: unparsable JSON, no repo, an empty or repeated repo, a missing or empty map, a map entry with an
    // empty side or mapping a text to itself.
    [[nodiscard]] std::expected<RenameSymbolsParams, Error> parse_rename_symbols_params(std::string_view params_json);

    // The name-map FILE the rename script writes (shared with rename-path --name-map): a JSON object of
    // "old text": "new text", or {"qualifiedNameMap": {...}}. A key given twice, an empty side, a value equal to
    // its key, a non-string value refuse.
    [[nodiscard]] std::expected<QualifiedNameMap, Error> parse_name_map_json(std::string_view text);

    // `qualified_name` with every occurrence of a map key that starts at an identifier boundary (the start, or
    // after a character that is not [A-Za-z0-9_]) replaced by its value, the longest key winning at each place --
    // the rename script's own \bOldname:: rule, so "Oldname::Mcp::f", "Foo<Oldname::T>" and "Oldname::OldnameIndexJob" (with an
    // "OldnameIndex" key) all map. A key ending in a separator (':', '.', '/') also maps the bare name before it
    // ("Oldname" -> "kaarne": the namespace symbol itself). A text inside an identifier ("MyOldname::x") is left.
    [[nodiscard]] std::string map_symbol_name(std::string_view qualified_name, const QualifiedNameMap& map);
    // The map read backwards (value -> key); the first key wins for a value given twice.
    [[nodiscard]] QualifiedNameMap reversed_name_map(const QualifiedNameMap& map);

    // The pairing of one file under `map` (map_symbol_name on the old side; pair_symbols' rule otherwise: ids in
    // both lists ignored, same kind and name, the n-th with the n-th by position only when the counts are equal).
    [[nodiscard]] SymbolPairing pair_symbols_in_place(std::vector<CarriedSymbol> before, std::vector<CarriedSymbol> after,
                                                      const QualifiedNameMap& map);

    // What APPLY's re-index (Indexing::force_reindex_files) does with one file, by its own per-file rules:
    // `skipped` (refused by the index rules or the secrets denylist, unreadable, no code grammar under a partial
    // boundary: index_file is never called, nothing is written), else the language, depth and content index_file is
    // given. Indexing links Storage, not the other way round: Indexing::rename_symbols_forecaster() supplies it.
    struct ForcedReindexForecast
    {
        std::optional<std::string> skipped;
        std::string language;
        IndexDepth depth = IndexDepth::FullNoBinaryBytes;
        std::string content;
    };
    using RenameSymbolsForecaster = std::function<std::expected<ForcedReindexForecast, Error>(
        Database&, const std::string& repo, const std::string& local_root, const std::string& stored_path)>;

    // The dry run alone, read-only (no row written; files on disk are read and hashed).
    [[nodiscard]] std::expected<JobDryRun, Error> rename_symbols_dry_run(Database& db, const RenameSymbolsParams& params);

    // `--measure` (after the commit, before APPLY): every file whose content on disk differs from its stored
    // blob goes through the REAL re-index (indexer.reindex) under a carry hook that records the pairing and then
    // fails on purpose, so index_file's transaction rolls back: what APPLY would pair, exactly, and nothing kept.
    // (force_reindex_files drops the extraction-cache rows of the NEW content first: a pure cache, normally
    // absent for content never indexed.) Call on a connection outside a transaction. Returns the report JSON.
    // measure == apply: it reads APPLY's refusals too -- `alreadyNew` (check_window) and a repo with
    // no file under its local root (check_root) go into `blocking`, and the CLI exits 5 on a non-empty one. It also
    // measures a changed file with no current symbol when index_file calls the hook for it (the symbols it gains are
    // APPLY's unpairedNew). Whether it does is decided as APPLY decides it: `forecaster` gives the
    // language and depth force_reindex_files would pass (a partial-boundary file is Declarations, NUL byte or not),
    // and index_file_calls_carry_hook(index_file_branch(...)) -- index_file's own rule -- reads them. It lists the
    // pairs (old id -> new id), capped at kRenameSymbolsListed; totals.pairsOmitted = wouldPair - pairs listed. A
    // file whose re-index would call no hook is never run (it would commit); one APPLY skips is listed under `errors`
    // and never run. A text or binary file with no symbol is only counted; one with symbols but no hook goes under
    // `errors`.
    [[nodiscard]] std::expected<std::string, Error> rename_symbols_measure(Database& db, const RenameSymbolsParams& params,
                                                                          const RenamePathIndexer& indexer,
                                                                          const RenameSymbolsForecaster& forecaster);

    // The job kind to register on a JobRunner (the CLI and the tests pass Indexing::rename_path_indexer()).
    [[nodiscard]] JobKind rename_symbols_job_kind(RenamePathIndexer indexer);
} // namespace Oldname::Storage
