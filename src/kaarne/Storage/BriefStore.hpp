// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// Launch briefs as append-only DB revisions over the
// v113 `brief` + `brief_revision` tables. Every statement on those tables
// lives here (no SQL outside stores).
//
// IMMUTABILITY: there is no UPDATE and no DELETE path in this store. A
// revision is written once; `<name>@v<N>` names the same bytes forever.
//   - append_brief_revision mints N+1 (1 for a new name) and never rewrites N.
//   - import_brief_revisions writes an EXPLICIT N (the `.kaarne/briefs/
//     <name>@v<N>.md` one-shot import): idempotent by (name, N, sha256) -- the
//     same bytes again are "unchanged" -- and refuses a different sha256 for
//     an (name, N) that already exists. All-or-nothing per call.
//
// BYTES: `text` is stored as a BLOB, verbatim (CRLF, a UTF-8 BOM, anything):
// what goes in comes back byte-identical, and sha256 is the lowercase hex
// SHA-256 of exactly those bytes (kaarne::sha256_hex).
//
// A refusal (bad name, oversize text, a sha conflict) carries
// Error::code == kBriefRefusedCode so a route can answer 4xx; any other code
// is a database failure.

#include "kaarne/Error.hpp"
#include "kaarne/Storage/Database.hpp"

#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace kaarne::Storage
{
    // Same cap as the file lookup (Mcp/Tools/LaunchBriefs.hpp kMaxBriefBytes).
    inline constexpr std::size_t kMaxBriefRevisionBytes = 64 * 1024;
    // A ref's version is at most six digits (LaunchBriefs' ref grammar).
    inline constexpr std::int64_t kMaxBriefRevision = 999999;
    // Error::code of a refusal (validation or conflict), never an sqlite code.
    inline constexpr int kBriefRefusedCode = -4113;

    // The brief-ref name grammar: [A-Za-z0-9][A-Za-z0-9_-]*, at most 200 bytes.
    [[nodiscard]] bool is_valid_brief_name(std::string_view name);

    // `<name>@v<N>`.
    [[nodiscard]] std::string brief_ref_of(std::string_view name, std::int64_t revision);

    struct BriefRevisionRow
    {
        std::int64_t brief_id = 0;
        std::string name;
        std::int64_t revision = 0;
        std::string text; // the raw bytes; empty in list_brief_revisions (bytes says how many)
        std::int64_t bytes = 0;
        std::string sha256;
        std::optional<std::int64_t> author_id; // nullopt = the operator
        std::string created_at;
        std::string note; // "" = none
    };

    struct BriefSummaryRow
    {
        std::int64_t brief_id = 0;
        std::string name;
        std::int64_t latest_revision = 0;
        std::int64_t revision_count = 0;
        std::string latest_sha256;
        std::string created_at;         // the brief's
        std::string latest_created_at;  // the latest revision's
    };

    struct BriefRevisionDraft
    {
        std::string name;
        std::string text;
        std::optional<std::int64_t> author_id;
        std::string note; // "" = stored NULL
    };

    // Appends revision N+1 of `draft.name` in `workspace_id` (creating the
    // brief at revision 1) and returns the new row. Joins the caller's
    // transaction when one is open.
    [[nodiscard]] std::expected<BriefRevisionRow, Error> append_brief_revision(
        Database& db, std::int64_t workspace_id, const BriefRevisionDraft& draft);

    struct BriefImportItem
    {
        std::string name;
        std::int64_t revision = 0;
        std::string text;
    };

    struct BriefImportResult
    {
        std::vector<std::string> imported;  // refs written by this call
        std::vector<std::string> unchanged; // refs already present with the same sha256
    };

    // Writes each item as revision `revision` of `name` (explicit N, gaps
    // allowed). Same (name, N, sha256) already stored -> "unchanged"; a
    // different sha256 for an existing (name, N) -> refused, naming every
    // such ref and both hashes; nothing is written unless every item passes.
    [[nodiscard]] std::expected<BriefImportResult, Error> import_brief_revisions(Database& db, std::int64_t workspace_id,
        std::span<const BriefImportItem> items, std::optional<std::int64_t> author_id, std::string_view note);

    // One revision with its text; nullopt when (name, N) is not stored.
    [[nodiscard]] std::expected<std::optional<BriefRevisionRow>, Error> find_brief_revision(
        Database& db, std::int64_t workspace_id, std::string_view name, std::int64_t revision);

    // Every brief of the workspace, by name.
    [[nodiscard]] std::expected<std::vector<BriefSummaryRow>, Error> list_briefs(Database& db, std::int64_t workspace_id);

    // Every revision of one brief, oldest first, WITHOUT text (bytes set).
    // Empty when the brief does not exist.
    [[nodiscard]] std::expected<std::vector<BriefRevisionRow>, Error> list_brief_revisions(
        Database& db, std::int64_t workspace_id, std::string_view name);

    // Every stored `<name>@v<N>` of the workspace, sorted (byte order).
    [[nodiscard]] std::expected<std::vector<std::string>, Error> list_brief_refs(Database& db, std::int64_t workspace_id);
} // namespace kaarne::Storage
