// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

#include "kaarne/Error.hpp"
#include "kaarne/Storage/Database.hpp"

#include <cstdint>
#include <expected>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace kaarne::Storage
{
    // The file content/history read layer behind
    // GET /api/repos/:id/file[/history]. Delegated Storage free functions
    // (the never-route-side-SQL rule); each doctested, including the
    // load-bearing blob-reachability refusal.

    struct FileContent
    {
        std::string path; // as stored (normalized)
        std::string blob_id;
        std::int64_t byte_len = 0;
        bool content_stored = true; // false = blob row exists but content is NULL (partial / declarations-only): `content` is then empty and means "not stored", NOT an empty file
        std::string content;    // raw bytes — the ROUTE decides text-ness (409 not_text) and size (413 too_large)
        std::string language;   // empty = NULL in file_state, passed through as-is
        std::string indexed_at; // empty = NULL
    };

    // Current content by (repo_id, path), or — with `blob_id` — a historical
    // version of THIS file. The reachability rule is load-bearing, not
    // pedantry: `blob` has no repo/workspace scoping of its
    // own (content-addressing shares blobs by design), so content is only
    // ever served THROUGH a file, and a requested blob must be this file's
    // current blob, appear in its file_blob_history, or appear in its
    // symbol_occurrence derivation. Anything else — including a blob that
    // genuinely exists on another file — comes back nullopt, exactly like a
    // path the repo doesn't track: "not found," never "forbidden," so the
    // route can't be used to probe what exists elsewhere.
    [[nodiscard]] std::expected<std::optional<FileContent>, Error> read_file_content(
        Database& db, std::int64_t repo_id, std::string_view path, std::optional<std::string_view> blob_id = std::nullopt);

    struct FileVersion
    {
        std::string blob_id;
        std::int64_t byte_len = 0;
        std::string observed_at;
        std::string source; // "history" (file_blob_history row) | "derived" (symbol_occurrence reconstruction)
    };

    struct FileHistory
    {
        std::string path;
        std::string current; // current blob_id (empty if file_state has none)
        std::vector<FileVersion> versions; // newest first, deduped by blob_id — history wins over derived
    };

    // "Our index is the highlighter": the
    // file's CURRENT symbols with their real tree-sitter byte spans, so
    // the browser styles and links definitions Kaarne actually KNOWS
    // instead of regex-guessing. Current-state only (symbol_current) —
    // spans are meaningless against any blob but the one they were
    // extracted from, so the route only attaches these when serving the
    // current version.
    struct FileSymbolSpan
    {
        std::string symbol_id;
        std::string name;
        std::string kind;
        std::int64_t start_byte = 0;
        std::int64_t end_byte = 0;
        std::int64_t start_line = 0;
    };
    [[nodiscard]] std::expected<std::vector<FileSymbolSpan>, Error> file_symbol_spans(
        Database& db, std::int64_t repo_id, std::string_view path);

    // The version list: file_blob_history rows UNION the symbol_occurrence
    // derivation (pre-migration data — two known holes:
    // symbol-less files leave no derivation, renames blur it), deduped by
    // blob_id with `history` winning, newest first. `source` is the honesty
    // flag — nobody is told a derived timestamp is more precise than it is.
    // nullopt = the repo doesn't track this path.
    [[nodiscard]] std::expected<std::optional<FileHistory>, Error> file_history(
        Database& db, std::int64_t repo_id, std::string_view path);
} // namespace kaarne::Storage
