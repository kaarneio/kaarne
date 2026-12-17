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
#include <unordered_map>
#include <vector>

namespace kaarne::Storage
{
    // Content-addressed blob storage, split out of SymbolStore's own
    // private `upsert_blob` helper because the ingest routes
    // need to write/read a blob directly — a raw uploaded file body has no
    // symbols to extract yet, and shouldn't have to fake a whole
    // `index_file` call just to get bytes into the `blob` table.
    //
    // `blob_id` is always `kaarne::sha256_hex(content)` — the caller
    // computes and verifies it (the ingest blob route rejects a body whose
    // hash doesn't match its claimed id before ever calling this), not
    // re-derived here, so this module never needs Hash.hpp.

    // Idempotent — content-addressing guarantees the same blob_id can only
    // ever mean the same bytes, so a second upload of a blob another
    // teammate already pushed is a free no-op, not an error. The one
    // exception is fill-if-null: a row whose `content` is NULL (a partial /
    // declarations-only index stores the blob row without its bytes) gets
    // its content filled by the next store of the same bytes.
    [[nodiscard]] std::expected<void, Error> store_blob(Database& db, std::string_view blob_id, std::string_view content);

    // Of `blob_ids`, the ones NOT already present in the `blob` table with
    // their bytes (a content-less row counts as missing, so the client
    // uploads the bytes) —
    // negotiate's `wantBlobs` answer: a second teammate uploading a repo
    // most of which the server already has gets back a manifest-sized list
    // that's mostly empty.
    [[nodiscard]] std::expected<std::vector<std::string>, Error> missing_blob_ids(
        Database& db, const std::vector<std::string>& blob_ids);

    // nullopt (not an error) for a blob_id nothing has ever uploaded, or
    // whose row has no stored content (NULL — never read as an empty file;
    // an empty blob is Some("")) — same "absence is a normal answer"
    // convention as SymbolStore::find_repo_id.
    [[nodiscard]] std::expected<std::optional<std::string>, Error> read_blob(Database& db, std::string_view blob_id);

    // path -> current file_state.blob_id, for every file this repo
    // currently tracks — the ingest commit plan's diff base: a manifest
    // entry whose path is either absent here or mapped to a different
    // blob_id is content that changed and needs re-indexing; every other
    // manifest entry is already up to date and gets skipped, the same way
    // the extraction cache already skips an unchanged file's re-parse.
    // Empty map (not an error) for a repo_root that's never been indexed.
    [[nodiscard]] std::expected<std::unordered_map<std::string, std::string>, Error> current_blob_ids(
        Database& db, std::string_view repo_root);

    // Give back the bytes
    // of blobs that only declarations-only (partial) files still reference.
    // For each id: `content` is set NULL (the row, its byte_len and every
    // reference to it stay) only when NO file_state with that blob_id has an
    // analysis_mode other than 'declarations', and NO file_blob_history row
    // of such a non-declarations file references it (the version viewer
    // would read those bytes). Blobs are content-addressed and shared across
    // files and repos, so this guard — not the caller — decides. A blob that
    // is already content-less, unknown, or still needed is left alone (not
    // an error). One transaction for the whole list. Returns how many rows
    // actually had their content cleared. SQLite returns the pages only on
    // VACUUM.
    //
    // Called ONLY by the explicit index(action="reclaim") tool action —
    // never by index_file, a directory job or
    // auto-repair: reclaim is never automatic on a full -> partial downgrade.
    // `cleared_ids`, when given, receives the ids whose content this call
    // actually cleared (so a caller can report honest bytes).
    [[nodiscard]] std::expected<std::size_t, Error> reclaim_blob_content(
        Database& db, const std::vector<std::string>& blob_ids, std::vector<std::string>* cleared_ids = nullptr);

    // The candidates index(action="reclaim")
    // offers for one repo: blob ids referenced by THIS repo's files whose
    // file_state.analysis_mode is 'declarations' (their current blob, and
    // the blobs of their own version trail — the "old blob ids of the files
    // just rewritten"), whose content is still stored, and that
    // reclaim_blob_content's guard would accept: no file_state anywhere (any
    // repo) with that blob and a mode other than 'declarations', and no
    // file_blob_history row of such a file. Same predicate as the guard,
    // evaluated as one set query; the guard inside reclaim_blob_content is
    // still the safety net. Ordered by blob_id; `limit` must be > 0.
    struct ReclaimableBlob
    {
        std::string blob_id;
        std::int64_t byte_len = 0;
    };
    [[nodiscard]] std::expected<std::vector<ReclaimableBlob>, Error> find_reclaimable_blobs(
        Database& db, std::int64_t repo_id, std::int64_t limit);

    // Count and total byte_len of every find_reclaimable_blobs candidate of
    // the repo (no limit) — the dry run's answer and the confirm check.
    struct ReclaimableSummary
    {
        std::int64_t count = 0;
        std::int64_t bytes = 0;
    };
    [[nodiscard]] std::expected<ReclaimableSummary, Error> summarize_reclaimable_blobs(Database& db, std::int64_t repo_id);
} // namespace kaarne::Storage
