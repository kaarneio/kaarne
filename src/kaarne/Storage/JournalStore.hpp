// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

#include "kaarne/Error.hpp"
#include "kaarne/Storage/Database.hpp"
#include "kaarne/Storage/Pagination.hpp"

#include <cstdint>
#include <expected>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace kaarne::Storage
{
    // The Journal: an append-only
    // friction/usability log, deliberately shaped OPPOSITE to `memory`
    // (MemoryStore.hpp: supersede-on-write, one CURRENT version per topic)
    // and to work's doc-40 real mutability (WorkStore.hpp: title/summary/
    // doc_path/body all gained edit paths, with a queryable trail) — many
    // timestamped rows accumulate under one named subject over time, and
    // NONE of them are ever superseded, edited, or deleted. `journal` is
    // the named subject/container (a title like "Tool Usability" or "MCP
    // friction"); `journal_entry` is one immutable note appended under it.
    // The point IS the accumulated history, not a current snapshot.
    //
    // Sharper invisibility than anything else in Kaarne: `memory.kind =
    // 'session'` is merely excluded BY DEFAULT from search (reachable via
    // `kinds:["session"]`) — journal entries must be genuinely UNREACHABLE
    // by `digest`, `recall`, and `search` in every mode. That guarantee
    // holds structurally, not by filtering: no journal_fts virtual table
    // exists at all (Schema.cpp's own comment on the DDL), no embedding
    // rows are ever written for a journal/journal_entry owner_kind, and
    // memory_link's target_kind never names one. work_link's target_kind
    // CAN name one ("journal_entry" — a plan/task/question tracking
    // friction against a specific entry), but only as an opaque target_id
    // reference, same as its existing "commit" convention: nothing in
    // digest/recall/search ever traverses work_link to pull target
    // content, so that reference doesn't open a second path to entry
    // text. `read_journal` below is still the ONLY function anywhere in
    // Kaarne that returns entry content — see journal_tool_test.cpp's
    // exclusion tests for the actual regression coverage proving
    // digest/recall/search never reach it.
    struct JournalProvenance
    {
        std::int64_t workspace_id = 0;
        std::optional<std::int64_t> author_id; // CallContext::principal; nullopt = the operator
    };

    // Creates a NEW journal. `title` is a free-text subject name, not
    // validated unique — append_entry's own id-or-title resolution is what
    // surfaces an "ambiguous" error if the caller lets duplicate titles
    // accumulate in one workspace; create_journal itself never refuses a
    // repeat title outright (the schema carries no UNIQUE(workspace_id,
    // title) for exactly this reason — see Schema.cpp's own comment).
    [[nodiscard]] std::expected<std::string, Error> create_journal(
        Database& db, std::string_view title, const JournalProvenance& provenance);

    // Resolves `id_or_title` to a journal_id scoped to `workspace_id` — the
    // same id-or-title convention as WorkStore's resolve_work_id, but
    // workspace-scoped throughout (a journal_id from another workspace is
    // "not found", not leaked existence). A value that names an existing
    // journal_id IN THIS WORKSPACE wins outright (checked first — ids are
    // globally unique, so at most one row can ever match); otherwise it's
    // matched as a TITLE against this workspace's own journals. nullopt =
    // no match at all; more than one title match is an Error (ambiguous —
    // the caller must disambiguate by id), never a silent pick.
    [[nodiscard]] std::expected<std::optional<std::string>, Error> resolve_journal_id(
        Database& db, std::string_view id_or_title, std::int64_t workspace_id);

    // Appends one entry to an existing journal (resolved via
    // resolve_journal_id — id or title, `provenance.workspace_id` scopes
    // the lookup). Errors — never silently creates a journal — when
    // nothing resolves, or when resolution is ambiguous. Returns the new
    // entry_id. There is no corresponding update/delete anywhere in this
    // file: append is the only write past a journal's own creation.
    [[nodiscard]] std::expected<std::string, Error> append_entry(
        Database& db, std::string_view journal_id_or_title, std::string_view body, const JournalProvenance& provenance);

    struct JournalEntryRow
    {
        std::string entry_id;
        std::string body;
        std::optional<std::int64_t> author_id;
        std::string created_at;
    };

    struct JournalSummary
    {
        std::string journal_id;
        std::string title;
        std::int64_t entry_count{};
        std::string created_at;
        std::optional<std::string> last_entry_at; // nullopt = no entries yet
    };

    // Lists every journal in a workspace — titles/metadata ONLY, never
    // entry content (that's read_journal's sole job, unchanged). This is
    // for the dashboard's own discoverability: a human browsing the Knowledge
    // section should be able to find what journals exist, same as they can
    // browse Sessions or Memories. This does NOT weaken the digest/recall/
    // search invisibility guarantee: those three are agent-facing content
    // paths, and this function returns no `body` field for any entry, ever
    // — just a per-journal title and count, the same kind of metadata a
    // directory listing shows without opening any file.
    [[nodiscard]] std::expected<std::vector<JournalSummary>, Error> list_journals(
        Database& db, std::int64_t workspace_id);

    // The plain-SQL-backed pagination shape (Pagination.hpp's own doc
    // comment: one table, one WHERE clause, a real COUNT(*) — the
    // list_repo_files convention, not Storage::search's in-memory
    // slice_page, since a journal's entries are never ranked/merged from
    // multiple sources).
    struct JournalPage
    {
        std::string journal_id;
        std::string title;
        std::vector<JournalEntryRow> entries; // oldest first — a history reads chronologically
        std::int64_t total{};                 // this journal's entry count, unfiltered
        int page{1};
        int page_size{kDefaultPageSize};
    };

    // THE only read path for journal entry content anywhere in Kaarne.
    // `workspace_id` scopes id-or-title resolution exactly like
    // append_entry's provenance does. nullopt = no such journal (missing,
    // or it belongs to a different workspace); an ambiguous title match
    // surfaces as an Error, same as resolve_journal_id's own contract.
    [[nodiscard]] std::expected<std::optional<JournalPage>, Error> read_journal(
        Database& db, std::string_view journal_id_or_title, std::int64_t workspace_id, PageRequest page_request);
} // namespace kaarne::Storage
