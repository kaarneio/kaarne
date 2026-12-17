// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// The job
// kind "rename_path": a folder (or one file) was renamed INSIDE a repo, old
// repo-relative prefix -> new prefix. Without it the index sees a missing file
// plus a new one: forget_deleted_file retires the old row with its version
// trail, and the new path starts with an empty history.
//
// A job kind on the JobRunner (Storage/JobStore.hpp), the move_root
// shape (Storage/MoveRoot.hpp): the dry run, the confirm with the expected
// count, the hold on the repo, the database copy before the first writing
// phase and resume after a restart are JobRunner's. Two steps around the
// user's own rename on disk (pause_after_prepare):
//
//   PREPARE  confirm(expectedCount): the repo is held (no index run, no
//            auto-repair touches it -- the rows of the old paths survive the
//            rename); the job stops at 'prepared'.
//   (the user renames the folder on disk)
//   APPLY    resume: check_disk (refuses, writing nothing, while an old path
//            is still there and its new one is not) -> move_rows (file.path,
//            symbol.path, symbol_current.path, dirty_path.path by prefix;
//            file_id kept, so file_state and file_blob_history stay) ->
//            record_rename (one rename_map row, kind repo_path_prefix) ->
//            reindex (a forced re-index of the moved files: their symbol ids
//            hash the path) -> resolve (the repo's entity and edge pass) ->
//            verify.
//
// A row is moved only when its new path exists on disk, its old one does not,
// and no other row already holds the new path. Every other row under the old
// prefix is listed in the report ("rows left", with the reason) and never
// touched. Links (memory_link / work_link of kind file) that point into the
// old prefix are listed, not rewritten (unless rewriteLinks, above).
//
// params_json: {"repo": "<workspace/repo>", "from": "<old prefix>", "to": "<new prefix>",
//               "qualifiedNameMap": {"Oldname::": "kaarne::"}, "rewriteLinks": true}   (both optional)
// The prefixes are repo-relative ('/' or '\\', no leading '/', no "..").
//
// A symbol id hashes
// the path and the qualified name, so the forced re-index gives every moved
// symbol a new id. During it, each moved file's symbols that disappear are
// paired with the ones that appear (same kind, same qualified name after the
// qualifiedNameMap, same order among equals), in the SAME transaction as the
// file's re-index; one rename_map row (kind symbol_id, old id -> new id) per
// pair. memory_link / work_link rows are never rewritten: the readers
// (memories_for_target, list_tasks' target filter, walk_graph's start) follow
// the pairs. What is not paired is listed in the job report ("symbols").
//
// "rewriteLinks": true adds one step, rewrite_links (after record_rename), that
// rewrites the TEXT of the links naming the old prefix: memory_link.target_id
// and work_link.target_id of kind file or path, repo-relative or absolute under
// the repo's local_root, `from` -> `to` (the rest of the text byte for byte).
// The dry run counts them (expectedCount = rows to move + link texts) and lists
// a sample; the step writes one audit entry per changed row into the job report
// ("links": rewritten / merged counts + "audit"), skips a row whose rewritten
// twin already exists (the old row is dropped, listed as merged), and a second
// run finds nothing to change. Off by default: without it links are listed, not
// rewritten. No rename_map row is written for it (the kinds are a CHECK; the
// path prefix is already recorded as repo_path_prefix).
//
// The reverse is the same job with `from` and `to` swapped (after the user
// renames the folder back). Apply rewrites index rows: on the live instance it
// needs the user's confirmation.

#include "kaarne/Error.hpp"
#include "kaarne/Storage/Database.hpp"
#include "kaarne/Storage/JobStore.hpp"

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
    inline constexpr std::string_view kRenamePathKind = "rename_path";
    // File rows read and moved per batch of move_rows.
    inline constexpr int kRenamePathBatchRows = 200;
    // Files re-indexed per batch of reindex (each one an index_file transaction).
    inline constexpr int kRenamePathReindexBatch = 25;
    // Files per chunk of the resolve pass.
    inline constexpr int kRenamePathResolveChunk = 50;

    // At most this many unpaired symbols are listed in the job report (the counts stay whole).
    inline constexpr std::size_t kSymbolCarryListed = 500;

    // One pair of an explicit manifest -- the user already
    // moved (and maybe edited) the file on disk; the manifest says which row it was and binds the evidence:
    //   params_json: {"repo": "...", "pairs": [{"from": "a/x.gd", "to": "c/x2.gd", "fileId": 12,
    //                 "indexedHash": "<file_state.blob_id of the row>", "destinationHash": "<sha256 of `to` on disk>"}],
    //                 "qualifiedNameMap": {...}, "rewriteLinks": true}   (the last two optional, as for a prefix)
    // instead of "from"/"to" (one or the other, never both). One job, one hold, one database copy for every pair.
    // A pair applies only while the row at `from` is still fileId with indexedHash, `to` is on disk with
    // destinationHash, `from` is gone from disk, no other row holds `to` and `to` is not inside another registered
    // repo's root; the dry run, APPLY's check_disk (nothing written) and each move batch (rolled back) check it again.
    // A row already at `to` with ITS fileId is this job's own earlier move (a resume), never a foreign row. Refused
    // when parsed: duplicate from (one-to-many), duplicate to (many-to-one), one fileId twice, a `to` that is another
    // pair's `from` (an open chain a->b with c->a needs two jobs, a swap or a cycle a temporary path), absolute or ".."
    // paths, from == to, malformed evidence.
    // An edited destination is a content change: the re-index records it as a new version of the same file_id.
    struct RenamePathPair
    {
        std::string from;
        std::string to;
        std::int64_t file_id = 0;
        std::string indexed_hash;
        std::string destination_hash;
    };

    struct RenamePathParams
    {
        std::string repo;
        std::string from;
        std::string to;
        // Non-empty = pairs mode (from / to are empty then).
        std::vector<RenamePathPair> pairs;
        // qualified-name prefix -> replacement (e.g. "Oldname::" -> "kaarne::"); empty = names unchanged.
        std::vector<std::pair<std::string, std::string>> qualified_name_map;
        // Also rewrite the link texts (memory_link / work_link target_id of kind file|path) from `from` to `to`.
        bool rewrite_links = false;
    };

    [[nodiscard]] std::string rename_path_params_json(const RenamePathParams& params);
    // Refuses: unparsable JSON, an empty repo, an empty / absolute / ".."
    // prefix, from == to, one prefix inside the other; a qualifiedNameMap
    // that is not an object of non-empty strings, or maps a prefix to itself.
    // The prefixes come back '/'-separated without a trailing '/'. The
    // reverse swaps the name map too. Pairs mode: "pairs" instead of from/to (see
    // RenamePathPair); the reverse of a pair swaps its paths and expects the
    // content unchanged (both hashes = destinationHash).
    [[nodiscard]] std::expected<RenamePathParams, Error> parse_rename_path_params(std::string_view params_json);
    [[nodiscard]] RenamePathParams reversed_rename_path_params(const RenamePathParams& params);

    // The indexer the reindex and resolve phases call (Indexing links Storage,
    // not the other way round): the CLI and the tests pass
    // Indexing::force_reindex_files / Indexing::resolve_repo_chunk.
    struct RenamePathIndexer
    {
        // Re-index these repo-relative paths of `repo` from `local_root`, the
        // unchanged-content cache set aside. Called outside a transaction.
        std::function<std::expected<void, Error>(Database&, const std::string& repo, const std::string& local_root,
                                                 const std::vector<std::string>& paths)>
            reindex;
        // One chunk of the repo's resolve pass: "" first; nullopt = complete.
        std::function<std::expected<std::optional<std::string>, Error>(Database&, const std::string& repo, const std::string& cursor)> resolve;
    };

    // The dry run alone, read-only. `report_json` is the report the job stores.
    [[nodiscard]] std::expected<JobDryRun, Error> rename_path_dry_run(Database& db, const RenamePathParams& params);

    // The read-only PREFLIGHT of a rename map (the map file the rename script writes: fileJobs[],
    // paths{}, folders{}) against this database, before any job is prepared. `checkout_root` is the checkout the map's
    // checkout-relative paths are under. An OFFENDER (report "offenders", counted in `offenders`) is: a file job whose
    // repo key is not in the database or has no local root, whose source does not lie in that repo at that repo-relative
    // path (another repo owns it, or none), whose source is not indexed (its rename-path job would move 0 rows), or whose
    // target is indexed already; a map path no registered repo holds; a folder with no registered repo at or under it.
    // A map path its repo does not index is LISTED (report "paths.unindexed", `unindexed`), not an offender: it has no
    // file_id or history to keep. Refuses (error) only a map that is not JSON or lacks one of the three keys.
    struct RenameMapCheck
    {
        std::string report_json = "{}";
        std::int64_t offenders = 0;
        std::int64_t unindexed = 0;
    };
    [[nodiscard]] std::expected<RenameMapCheck, Error> rename_map_check(Database& db, std::string_view map_json, std::string_view checkout_root);

    // The job kind to register on a JobRunner. Refuses nothing itself; a kind
    // whose indexer has an empty function fails its reindex/resolve phase.
    [[nodiscard]] JobKind rename_path_job_kind(RenamePathIndexer indexer);

    // The row move of one file (move_rows' statements, also used by the index
    // run's recognised rename): file.path, symbol_current.path,
    // symbol.path and the dirty mark go from `from` to `to`; the file_id stays,
    // so file_state and file_blob_history stay. Call inside a transaction.
    [[nodiscard]] std::expected<void, Error> move_file_row(Database& db, std::int64_t repo_id, std::int64_t file_id, const std::string& from,
                                                           const std::string& to);

    // The force of the forced re-index (Indexing::force_reindex_files): drops
    // the extraction cache rows of one blob, so the next index_file of that
    // content re-parses (and writes the rows back). A pure cache: nothing else
    // reads it as truth.
    [[nodiscard]] std::expected<void, Error> forget_extraction_cache(Database& db, std::string_view blob_id);

    // The stored path of row `file_id` right now; nullopt when the row is gone.
    // Read-only, one statement. The index run asks it right before it forgets a deletion: a row another run has moved
    // since the deletion list was made is no longer that deletion.
    [[nodiscard]] std::expected<std::optional<std::string>, Error> file_row_path(Database& db, std::int64_t file_id);
    // Row `file_id` right now -- its stored path and its current content
    // (file_state.blob_id, "" = none); nullopt when the row is gone. Read-only, one statement: the job guard's read.
    struct FileRowNow
    {
        std::string path;
        std::string blob_id;
    };
    [[nodiscard]] std::expected<std::optional<FileRowNow>, Error> file_row_now(Database& db, std::int64_t file_id);

    // What the index already knows about every tracked row of one repo that the move
    // candidate search (Indexing::move_candidate_query) needs to tell a missing row's NEW place among the tracked rows:
    // when the index first stored content for a row and when it last read it. Read-only, one statement. A stamp the
    // index never wrote is empty (rows from before v19 have no version trail stamps).
    struct MoveEvidenceRow
    {
        std::int64_t file_id = 0;
        std::string path;                 // stored spelling
        std::string blob_id;              // current content (file_state.blob_id); empty = none
        std::optional<std::int64_t> byte_len; // that blob's length
        std::string first_seen;           // MIN(file_blob_history.observed_at)
        std::string last_seen;            // MAX(file_state.indexed_at, MAX(file_blob_history.observed_at))
    };
    [[nodiscard]] std::expected<std::vector<MoveEvidenceRow>, Error> list_move_evidence(Database& db, std::string_view repo_root);

    // ---- The kept-row record (table file_kept, schema 148) ------------------
    //
    // A tracked row whose file is missing but that an index run KEEPS (it looks moved: rule A/B of
    // Indexing::MoveCandidateSource) where the tool used to forget it gets one record:
    // "missing since kept_at". What a record changes (Indexing/DirectoryIndexJob.hpp, the sweep in ToolsMemory.cpp):
    //   - another indexed file moved onto its path by the move rules makes the kept row give way;
    //     other content at its path gives way in index_file (as the tool did before the record existed);
    //   - its own content back at its path clears the record (index_file);
    //   - it counts in no move-uniqueness rule of other rows and not toward the auto-repair mass guard; a prompt never
    //     asks it again (only a directory run does).
    // Cleared by forget_deleted_file, move_file_row and index_file. Invariant: a record exists only
    // while its row's file is not at its path (or the last writer to look found it missing).
    struct KeptRow
    {
        std::int64_t file_id = 0;
        std::string path;    // stored spelling
        std::string blob_id; // the row's current content (file_state.blob_id); "" = none
        std::string kept_at; // the UTC time of the first keep ("YYYY-MM-DD HH:MM:SS")
    };
    // Every record of the repo rooted at `repo_root`, by path. Read-only.
    [[nodiscard]] std::expected<std::vector<KeptRow>, Error> list_kept(Database& db, std::string_view repo_root);
    // The matched insert: writes a record only while `file_id` is still at `path` with content `blob_id` ("" = no
    // file_state) -- true when a record was written, false when it did not match or one already existed (its kept_at
    // stays). The caller reads the disk (Gone) in the same write job.
    [[nodiscard]] std::expected<bool, Error> record_kept(Database& db, std::int64_t file_id, std::string_view path, std::string_view blob_id);
    [[nodiscard]] std::expected<void, Error> clear_kept(Database& db, std::int64_t file_id);
    // The record of the row stored at `path` (normalize_path'd) of the repo, if that row has one. A point read.
    [[nodiscard]] std::expected<std::optional<KeptRow>, Error> kept_row_at(Database& db, std::int64_t repo_id, std::string_view path);
    [[nodiscard]] std::expected<std::optional<KeptRow>, Error> kept_row_at(Database& db, std::string_view repo_root, std::string_view path);


    // One symbol_current row of a file, as the pairing sees it.
    struct CarriedSymbol
    {
        std::string symbol_id;
        std::string kind;
        std::string qualified_name;
        std::int64_t start_byte = 0;
    };

    struct UnpairedSymbol
    {
        CarriedSymbol symbol;
        bool old_side = true; // true = disappeared (a link to it is not carried), false = appeared
        std::string reason;
    };

    struct SymbolPairing
    {
        std::vector<std::pair<std::string, std::string>> pairs; // (old id, new id)
        std::vector<UnpairedSymbol> unpaired;
    };

    // `qualified_name` with the longest matching prefix of `map` replaced; a
    // prefix ending in a separator ("Oldname::", "Oldname.") also maps the bare
    // name before it ("Oldname" -> "kaarne": the namespace symbol itself).
    [[nodiscard]] std::string map_qualified_name(std::string_view qualified_name, const std::vector<std::pair<std::string, std::string>>& map);

    // The pairing of one file: ids in both lists are unchanged and ignored;
    // each disappeared symbol pairs with the appeared one of the same kind and
    // the same (mapped) qualified name, the n-th with the n-th in start_byte
    // order -- only when both sides hold the same number of such symbols
    // (otherwise every one of them is listed, never paired by a guess).
    [[nodiscard]] SymbolPairing pair_symbols(std::vector<CarriedSymbol> before, std::vector<CarriedSymbol> after,
                                             const std::vector<std::pair<std::string, std::string>>& map);

    // What index_file hands the active carry for one re-indexed file, inside
    // its own transaction: the file's symbol_current rows before and after.
    struct SymbolCarryFile
    {
        std::int64_t repo_id = 0;
        std::int64_t file_id = 0;
        std::string path;
        std::vector<CarriedSymbol> before;
        std::vector<CarriedSymbol> after;
    };
    using SymbolCarryHook = std::function<std::expected<void, Error>(Database&, const SymbolCarryFile&)>;

    // The rename job's reindex phase sets this around its indexer call (the
    // indexer lives in Indexing, which calls index_file on the same thread):
    // while it lives, index_file of a file of `repo_id` calls `hook` before it
    // commits, so the pairs are written with the re-index or not at all.
    // Thread-local; scopes do not nest (the inner one wins until it ends).
    class SymbolCarryScope
    {
    public:
        SymbolCarryScope(std::int64_t repo_id, SymbolCarryHook hook);
        ~SymbolCarryScope();
        SymbolCarryScope(const SymbolCarryScope&) = delete;
        SymbolCarryScope& operator=(const SymbolCarryScope&) = delete;

    private:
        std::int64_t repo_id_ = 0;
        SymbolCarryHook hook_;
        const SymbolCarryScope* previous_ = nullptr;
        friend const SymbolCarryHook* active_symbol_carry(std::int64_t repo_id);
    };
    // The hook of the scope active on this thread for `repo_id`; nullptr = none.
    [[nodiscard]] const SymbolCarryHook* active_symbol_carry(std::int64_t repo_id);

    // The readers' side. Every id a rename job carried, directly or through a
    // chain, to `symbol_id` (itself excluded; bounded). Empty for a text that
    // is not a symbol id (64 hex characters) -- no query is made then.
    [[nodiscard]] std::expected<std::vector<std::string>, Error> symbol_id_predecessors(Database& db, std::string_view symbol_id);
    // The newest id `symbol_id` was carried to that is a current symbol
    // (following the chain); nullopt when none is.
    [[nodiscard]] std::expected<std::optional<std::string>, Error> current_symbol_successor(Database& db, std::string_view symbol_id);
} // namespace Oldname::Storage
