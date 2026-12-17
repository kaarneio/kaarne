// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

#include "kaarne/Error.hpp"
#include "kaarne/Storage/Database.hpp"
#include "kaarne/Storage/DeferredServedMarks.hpp"

#include <chrono>
#include <cstddef>
#include <expected>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace kaarne::Storage
{
    // One link from a memory to a target it's about — a symbol, a file, or
    // a bare path glob (see memory_link's schema: target_kind/target_id
    // are free-form strings, not foreign keys, since a memory can outlive
    // the symbol it was written about).
    struct MemoryLink
    {
        std::string target_kind; // "symbol" | "file" | "path"
        std::string target_id;
        std::string relation = "relates_to";
    };

    struct RememberResult
    {
        std::string memory_id;
        std::optional<std::string> superseded; // the old memory_id this one replaced, if any
    };

    // The four v3 columns — bundled
    // separately from remember()'s other, longer-standing parameters
    // rather than growing its positional-argument list to eleven.
    // `author_id` comes from `CallContext::principal`, never a tool
    // argument (nothing upstream of authentication may hand this a
    // principal it didn't verify itself)
    // — nullopt for the operator (stdio/--add-principal), which leaves the
    // column NULL, the same honest "no forged attribution" reasoning
    // CallContext.hpp documents. `repo_id`/`workspace_id` come from the
    // caller's resolved `repo` argument, if any — nullopt means "not about
    // one particular project," same as a memory has always been allowed to
    // be. `visibility` defaults to `"workspace"`, matching the column's own
    // schema default.
    struct MemoryProvenance
    {
        std::optional<std::int64_t> author_id;
        std::optional<std::int64_t> repo_id;
        std::optional<std::int64_t> workspace_id;
        std::string visibility = "workspace"; // "private" | "workspace"
    };

    // Writes a fact/decision/lesson/preference. `superseded_by`'s intent is
    // inverted here on purpose: `supersedes` names the *old* memory this
    // new one replaces, so the caller says "this replaces X" once, rather
    // than writing the new memory first and then separately updating the
    // old one's `superseded_by` — one call, one clear direction. A current
    // memory is never deleted; a superseded memory stays fully retrievable
    // by id, just excluded from "current", until the retention sweep
    // (MemoryRetention.hpp) purges it after
    // memory.superseded_retention_days without surfacing, leaving a
    // tombstone. Superseding stamps the old memory's retention clock.
    // `importance`: the closed 4-value enum from memory's own
    // schema — 0=low, 1=normal, 2=high, 3=critical. Defaulted so callers
    // that predate the field keep writing "normal" unchanged; kind-based
    // defaults ("preference" implies high, etc.) are the remember TOOL's
    // semantics, applied in its handler — storage takes the value as given.
    [[nodiscard]] std::expected<RememberResult, Error> remember(
        Database& db,
        std::string_view kind, // "fact" | "decision" | "lesson" | "preference"
        std::string_view scope,
        std::string_view title,
        std::string_view body,
        std::string_view source,
        const std::vector<MemoryLink>& links,
        std::optional<std::string_view> supersedes,
        const MemoryProvenance& provenance,
        int importance = 1);

    struct MemorySummary
    {
        std::string memory_id;
        std::string kind;
        std::string title;
        std::string body;
    };

    // Non-superseded memories linked to `target_id` (any `target_kind`) —
    // used by `graph`'s `include_memories` option and kept here (not in
    // Search.cpp) since it's a small, direct lookup rather than a ranked
    // search.
    //
    // `viewer_principal_id`, the visibility filter:
    // nullopt (the operator — stdio/--add-principal) sees every memory
    // regardless of `visibility`, matching the local-first promise
    // documented at CallContext.hpp. A real principal only sees rows where
    // `visibility = 'workspace'` OR `author_id` is their own — a
    // `'private'` memory authored by someone else is excluded entirely,
    // not just hidden from the summary.
    [[nodiscard]] std::expected<std::vector<MemorySummary>, Error> memories_for_target(
        Database& db,
        std::string_view target_id,
        std::optional<std::int64_t> viewer_principal_id = std::nullopt);

    // Memory distillation's own read primitive: given
    // explicit source memory ids, returns each row's kind/title/body/
    // importance (kind/importance feed the distilled memory's own
    // defaults; title/body feed the generation prompt text) plus whether
    // it's already superseded — a caller may reasonably distill an
    // already-superseded chain further, but the tool surfaces that rather
    // than hiding it. Same visibility predicate as memories_for_target/
    // list_memory_overviews: a `viewer_principal_id` caller only sees
    // `visibility = 'workspace'` rows or their own `'private'` ones;
    // nullopt (the operator) sees everything. An id that doesn't exist, or
    // exists but isn't visible to `viewer_principal_id`, is reported
    // through `missing` rather than silently dropped — the tool handler
    // turns a non-empty `missing` into a refused error, since distilling a
    // silently-smaller set than what the caller asked for would
    // misrepresent what went into the result.
    struct MemoryForDistillation
    {
        std::string memory_id;
        std::string kind;
        std::string title;
        std::string body;
        int importance = 1;
        bool superseded = false;
    };
    struct MemoriesByIdsResult
    {
        std::vector<MemoryForDistillation> found;
        std::vector<std::string> missing;
    };
    [[nodiscard]] std::expected<MemoriesByIdsResult, Error> memories_by_ids(
        Database& db, const std::vector<std::string>& memory_ids, std::optional<std::int64_t> viewer_principal_id);

    // A full round-trippable memory row, including ones `remember` has
    // superseded (export is a backup, not just "current" state) and its
    // links — everything import_memories needs to recreate it exactly,
    // including the original memory_id (memories are user-authored and not
    // content-addressed, so there's no way to regenerate one that's lost).
    struct MemoryRecord
    {
        std::string memory_id;
        std::string kind;
        std::string scope;
        std::string title;
        std::string body;
        std::string created_at;
        std::string source;
        std::optional<std::string> superseded_by;
        std::vector<MemoryLink> links;

        // The same v3 columns MemoryProvenance carries into remember() —
        // round-tripped byte-for-byte by export_memories/import_memories
        // (both must carry them: dropping them would bring a restored
        // `'private'` memory back as `'workspace'` — a privacy escalation
        // in the one path meant to be a safety net).
        //
        // LIMITATION, not fixed by this pass: all three ids are real
        // foreign keys (memory.author_id/repo_id/workspace_id REFERENCE
        // principal/repo/workspace), enforced (SQLITE_DEFAULT_FOREIGN_KEYS=1).
        // Round-tripping into the SAME database (the actual "backup before
        // a risky schema change, restore after" use case this table
        // exists for) works because the referenced rows are already there.
        // Moving an export into a genuinely different database (this
        // struct's own comment names that as a supported case) will fail
        // import_memories' INSERT with a foreign-key violation the moment
        // any of these three ids don't already exist there — no id
        // remapping (e.g. by principal/workspace slug instead of raw id)
        // exists yet. Left as a real gap for whenever cross-database
        // memory portability is actually exercised, not silently
        // papered over with a NULL fallback that would just reintroduce
        // this same item's original bug in a new shape.
        std::optional<std::int64_t> author_id;
        std::optional<std::int64_t> repo_id;
        std::optional<std::int64_t> workspace_id;
        std::string visibility = "workspace";

        // round-tripped like the provenance columns above.
        // NOTE: an export carrying this field will not import into a
        // pre-v11 binary (same forward-only property the kind='session'
        // widening already had).
        int importance = 1;
    };

    // Every memory row and its links, ordered by created_at then memory_id
    // — the one table in Kaarne a schema change can't regenerate (symbols are
    // reproducible by re-indexing, memories are not). Meant to be called
    // before a risky schema change and the result handed to import_memories
    // afterwards, or moved into a different database entirely.
    [[nodiscard]] std::expected<std::vector<MemoryRecord>, Error> export_memories(Database& db);

    struct ImportSummary
    {
        std::size_t imported = 0;
        std::size_t already_present = 0;
    };

    // Re-inserts records from export_memories. Idempotent by memory_id: a
    // record whose memory_id already exists in `db` is left untouched (not
    // overwritten, not duplicated), so importing the same export twice, or
    // into a database that already has some overlap, is always safe to
    // retry. `superseded_by` is backfilled in a second pass after every
    // record in this import has been inserted, so a record can reference
    // another one later in the same list regardless of the list's order
    // (superseded_by is a foreign key — inserting it inline would fail if
    // the target row doesn't exist yet).
    [[nodiscard]] std::expected<ImportSummary, Error> import_memories(Database& db, const std::vector<MemoryRecord>& records);

    // The memory-management primitive behind
    // memory(action="update") and the dashboard's admin mutations. Exactly
    // two mutable things, deliberately: `importance` (the one field with
    // no other write path once a memory exists — its first consumer is
    // demoting backfilled "Plan shipped" decisions through the
    // front door) and after-the-fact supersession (`superseded_by`,
    // remember()'s own lifecycle applied late — the dashboard's "remove",
    // since memories are never deleted). Title/body/kind stay immutable:
    // a memory is a record, not a document; correcting one means writing
    // a successor that supersedes it.
    struct MemoryUpdate
    {
        std::optional<int> importance;               // 0-3, memory's own closed enum
        std::optional<std::string> superseded_by;    // must name an existing, different memory
    };
    [[nodiscard]] std::expected<void, Error> update_memory(Database& db, std::string_view memory_id, const MemoryUpdate& update);

    // MEMORY RESCOPE: re-home
    // memories between global / workspace / repo scope without losing,
    // deleting or re-ranking them. NO schema change (v103 is reserved):
    // the scope is the existing memory.workspace_id/repo_id pair, and the
    // edit trail is one memory_link row per rescope with the same
    // free-form shape distill already uses (target_kind="memory",
    // relation="distilled_from"): target_kind="rescope", relation=
    // "rescoped", target_id="<UTC time>|<from>-><to>|by <actor>|#<n>" (n = this memory's nth rescope, keeps two same-second moves distinct; from/to
    // read "global", "workspace:<slug>" or "repo:<root_path>"). Title, body,
    // kind, importance, superseded_by, author and visibility are never
    // touched; a superseded row may be rescoped too.
    //
    // Target semantics (mirror remember's tiers): a repo implies its
    // workspace (repo_id AND the repo's workspace_id are both written, as
    // remember does); a workspace alone clears repo_id; neither = global.
    struct MemoryRescopeTarget
    {
        std::optional<std::string> workspace_slug;
        std::optional<std::string> repo_root; // canonical "workspace_slug/repo_key" (repo.root_path)
    };

    // Who is rescoping. `principal_id` nullopt is the operator (stdio) —
    // always allowed. A real principal needs Maintainer+ in the TARGET
    // workspace and in the SOURCE workspace when the memory has one;
    // `is_admin` passes everywhere.
    struct MemoryRescopeActor
    {
        std::optional<std::int64_t> principal_id;
        bool is_admin = false;
        std::string label = "operator"; // the principal slug, for the trail
    };

    // Error::code values rescope_memories returns, so the tool and the
    // HTTP route can map them without parsing messages.
    inline constexpr int kRescopeNotFound = 7404;
    inline constexpr int kRescopeForbidden = 7403;
    inline constexpr int kRescopeInvalid = 7400;

    struct MemoryRescopeChange
    {
        std::string memory_id;
        std::string from; // "global" | "workspace:<slug>" | "repo:<root_path>"
        std::string to;
        bool changed = false; // false = already in the target scope (no write, no trail entry)
        std::string trail_entry; // the memory_link target_id written; empty when !changed
    };

    // ALL-OR-NOTHING over `memory_ids` (one transaction; every id is
    // validated and authorized before the first write). Unknown or
    // invisible ids are kRescopeNotFound; an unresolvable workspace/repo
    // or both given is kRescopeInvalid; a role shortfall is
    // kRescopeForbidden.
    [[nodiscard]] std::expected<std::vector<MemoryRescopeChange>, Error> rescope_memories(
        Database& db, const std::vector<std::string>& memory_ids, const MemoryRescopeTarget& target, const MemoryRescopeActor& actor);

    // One memory's rescope trail, oldest first (the memory_link rows
    // above), each as the raw target_id string.
    [[nodiscard]] std::expected<std::vector<std::string>, Error> memory_rescope_trail(Database& db, std::string_view memory_id);

    // GET /api/memories' row — provenance joined to
    // slugs (author/workspace slug, repo root_path) instead of raw ids,
    // superseded rows INCLUDED (the dashboard shows them with their
    // superseded-by pointer; hiding them would misrepresent history).
    // `viewer_principal_id` applies the visibility
    // predicate — a real principal sees `workspace` rows plus their own
    // `private` ones; nullopt (the operator) sees everything — the same
    // filter search_memories_impl applies, so the dashboard can't leak
    // what search wouldn't. Newest first (created_at DESC).
    struct MemoryOverview
    {
        std::string memory_id;
        std::string kind; // fact | decision | lesson | preference
        std::string title;
        std::string created_at;     // "YYYY-MM-DD HH:MM:SS" UTC, as stored; empty if never set
        std::string superseded_by;  // empty = current
        std::string visibility;     // workspace | private
        std::string author_slug;    // empty = operator-authored (no principal)
        std::string workspace_slug; // empty = not workspace-bound
        std::string repo_root;      // empty = not repo-bound
        int importance = 1;         // 0=low 1=normal 2=high 3=critical
        // The dashboard shows bodies, so
        // the overview carries it — a bounded table, not a firehose.
        // digest_section keeps ignoring it (titles are its budget shape).
        std::string body;
        // The producing surface ("work" for
        // goal-reached / ruling decisions, "" for hand-written), so digest
        // can tell a release marker from a standing rule without a title match
        // alone.
        std::string source;
    };
    [[nodiscard]] std::expected<std::vector<MemoryOverview>, Error> list_memory_overviews(
        Database& db, std::optional<std::int64_t> viewer_principal_id);

    // exact-id fetch, the memory half of "work rows only
    // resolve via work(action=\"list\"...)" (memories had no fetch-by-id
    // path at all: only update/export existed). A single-row query, not
    // list_memory_overviews filtered client-side — memory counts aren't
    // bounded the small way a workspace's goal count is, so scanning
    // everything just to find one row would reintroduce the same
    // unbounded-cost shape this query exists to prevent. Same
    // visibility predicate as list_memory_overviews/memories_by_ids: an
    // invisible-to-this-viewer row reads back as nullopt, same as a
    // genuinely missing id — never distinguishable from the outside,
    // so this can't be used to probe whether a private memory exists.
    [[nodiscard]] std::expected<std::optional<MemoryOverview>, Error> get_memory_overview(
        Database& db, std::string_view memory_id, std::optional<std::int64_t> viewer_principal_id);

    // The overviews of
    // exactly `memory_ids` (duplicates read once), for a work-board response
    // that renders links to them -- get_memory_overview for many ids, one
    // statement per kMaxMemoryOverviewIds ids, each row found through the
    // primary key, never a table scan. Same columns and visibility predicate
    // as list_memory_overviews; an unknown or invisible id is simply absent.
    // Order of the result is unspecified. `with_body` false reads an empty
    // body (a caller that needs only titles, e.g. a session link's label).
    inline constexpr std::size_t kMaxMemoryOverviewIds = 500;
    [[nodiscard]] std::expected<std::vector<MemoryOverview>, Error> get_memory_overviews(
        Database& db, const std::vector<std::string>& memory_ids, std::optional<std::int64_t> viewer_principal_id,
        bool with_body = true);

    // The once-per-sitting guard
    // behind `digest`'s hook wiring (ToolsMemory.cpp's handle_digest_tool).
    // `digest_served` is hook-serving STATE, unrelated to `memory` itself —
    // these two functions are the only thing that ever touches that table.
    // A SessionStart-triggered digest call always serves and calls
    // mark_digest_served unconditionally (re-marking an already-served
    // session is harmless — the upsert just refreshes served_at); a
    // UserPromptSubmit-triggered call checks digest_already_served FIRST
    // and stays silent if it's already true, so a long sitting gets the
    // brief exactly once regardless of how many prompts follow.
    [[nodiscard]] std::expected<bool, Error> digest_already_served(Database& db, std::string_view session_id);
    [[nodiscard]] std::expected<void, Error> mark_digest_served(Database& db, std::string_view session_id);

    // The per-item served-memory ledger (memory_served; see
    // its schema comment for why it's a separate table from
    // digest_served's gate). `served_by` is "digest" or "recall", matching
    // the CHECK. `served_by` is first-writer-wins per (session, memory) —
    // re-marking an id this session already saw only refreshes served_at, so
    // digest and recall can both record without coordinating.
    [[nodiscard]] std::expected<std::vector<std::string>, Error> served_memory_ids(Database& db, std::string_view session_id);
    // `served_at` is `now` formatted in C++ ("YYYY-MM-DD HH:MM:SS" UTC, the
    // same text datetime('now') writes) and bound. Re-marking an id this
    // session already has keeps the first `served_by` but REFRESHES
    // `served_at`: it was just shown again, and the TTL
    // below measures from the latest showing -- without the refresh an
    // expired row re-served by recall would stay old and re-inject on every
    // prompt.
    [[nodiscard]] std::expected<void, Error> mark_memories_served(Database& db, std::string_view session_id,
        const std::vector<std::string>& memory_ids, std::string_view served_by,
        std::chrono::system_clock::time_point now = std::chrono::system_clock::now());

    // The marks a Codex turn's digest/recall deferred, written
    // for `session_id` (the Codex thread) once that turn was accepted. Upserts,
    // so a retried job is harmless.
    [[nodiscard]] std::expected<void, Error> apply_deferred_served_marks(
        Database& db, std::string_view session_id, const DeferredServedMarks& marks);

    // The expiry fallback: the source-based
    // reset below needs a signal some sessions never send -- a launch-time
    // `claude --resume` runs SessionStart before MCP is up, so the mcp_tool
    // hook (and its source=resume) is skipped; Codex has no compact signal at
    // all. So recall dedups only against what this session was shown within
    // the last kServedLedgerTtl: a row served at or before now - ttl (or with
    // no served_at) is eligible again, fresher rows still suppress. Only
    // recall's candidate suppression reads this; digest_served (the
    // once-per-sitting gate) is a different table and is never aged.
    inline constexpr std::chrono::minutes kServedLedgerTtl{30};
    [[nodiscard]] std::string served_ledger_stamp(std::chrono::system_clock::time_point tp);
    [[nodiscard]] std::expected<std::vector<std::string>, Error> fresh_served_memory_ids(Database& db, std::string_view session_id,
        std::chrono::system_clock::time_point now, std::chrono::seconds ttl = kServedLedgerTtl);

    // The ledger above must not outlive the
    // context it describes. A SessionStart for the SAME harness session id whose
    // `source` says the conversation was compacted or resumed (a rotation
    // successor is a fresh launch -> a fresh id -> an empty ledger by
    // construction; "rotation" is accepted for a caller that reuses an id) means
    // the model no longer holds what was served, so those rows are dropped and
    // recall may show them again. Only these three sources reset: "startup" /
    // "clear" are new sittings with new ids, and anything else (including an
    // unsubstituted "${source}") is ignored.
    [[nodiscard]] bool is_served_ledger_reset_source(std::string_view source);
    // Deletes THIS session's memory_served rows only (an empty id is a no-op,
    // never a table-wide delete). digest_served (the once-per-sitting guard)
    // is deliberately left alone.
    [[nodiscard]] std::expected<void, Error> reset_served_memories(Database& db, std::string_view session_id);

    // Recall's OR-rung primitive: memories whose FTS text
    // PREFIX-matches one content word ("rank" finds "ranking" — FTS5 has
    // no stemming, the standing lesson, so the prefix star is what makes
    // a prompt's inflected words land at all). search()'s SearchTerms::Phrase
    // deliberately quotes the whole query as one phrase (no wildcards can
    // pass through Storage::search), hence a dedicated primitive rather
    // than a search() flag. Applies the same filters search's memory side
    // does — superseded excluded, kind='session' excluded, the
    // visibility predicate, permissive repo scoping (repo rows OR
    // global) — so recall can never surface what search would hide.
    // `word` must be a bare [a-z0-9_]+ token (recall's own reducer
    // guarantees it); anything else would need FTS escaping this
    // deliberately doesn't do.
    struct RecallWordHit
    {
        std::string memory_id;
        std::string title;
        std::string body;
        double bm25 = 0.0;
        int importance = 1;     // Recall blends it into the candidate score
        std::string created_at; // recall's mild recency term
    };
    // recall's workspace scope, applied in the query
    // (before the limit) -- see SearchIndex.hpp's MemoryRecallFilter for the
    // exact NULL/missing-workspace rule. Default = unscoped, as before.
    struct RecallWordScope
    {
        std::optional<std::int64_t> workspace_id;
        bool global_only = false;
    };
    // Rows come back critical-first, then by a title-weighted lexical order
    // (SearchIndex::recall_memories); `bm25` is the raw engine score.
    [[nodiscard]] std::expected<std::vector<RecallWordHit>, Error> recall_word_hits(
        Database& db, std::string_view word, int limit, std::optional<std::int64_t> repo_id,
        std::optional<std::int64_t> viewer_principal_id, const RecallWordScope& scope = {});

    // recall's IDF inputs over exactly the corpus recall_word_hits
    // searches (same repo/visibility/workspace scoping, live, non-session):
    // the number of memories prefix-matching `word`, or with an empty `word`
    // the number of memories in that corpus. Counts only -- never content.
    // For a principal with no explicit repo_id the visible-repos rule
    // is in the counted filter too, the same one
    // recall_word_hits queries with, so df/N describe only reachable rows.
    [[nodiscard]] std::expected<std::int64_t, Error> recall_document_count(
        Database& db, std::string_view word, std::optional<std::int64_t> repo_id,
        std::optional<std::int64_t> viewer_principal_id, const RecallWordScope& scope = {});

    struct TouchSessionResult
    {
        std::string memory_id;
        bool created = false;
    };

    // session_touch's insert-then-
    // update primitive, the SessionEnd hook's replacement (that event has
    // no MCP client context to call through).
    // `session_id` doubles as the memory_id (deterministic, no randomblob
    // needed), so an upsert is a single `WHERE memory_id = ?` lookup
    // rather than a link-table scan. First call for a session INSERTs a
    // thin kind="session" record (title from session_id, body carries
    // `cwd`; the row's own created_at already IS the session's
    // started-at, so there's no need to duplicate it inside body); every
    // later call UPDATEs body's `cwd` in place — created_at and the
    // memory_id itself never change after the first call. Always
    // `visibility = "private"` (the standing rule for
    // session records) — the caller sets that on `provenance` before
    // calling, same as every other field here.
    [[nodiscard]] std::expected<TouchSessionResult, Error> touch_session(
        Database& db, std::string_view session_id, std::string_view cwd, const MemoryProvenance& provenance);

    // `nudge`'s own throttle —
    // once per session PER `category` ("memory" | "search"), not once per
    // session outright, hence a separate table/pair of functions from
    // digest_already_served/mark_digest_served rather than literally
    // reusing them (see nudge_served's own schema comment).
    [[nodiscard]] std::expected<bool, Error> nudge_already_served(Database& db, std::string_view session_id, std::string_view category);
    [[nodiscard]] std::expected<void, Error> mark_nudge_served(Database& db, std::string_view session_id, std::string_view category);

    // Reads moved from
    // Mcp/Tools/ToolsMemory.cpp.
    //
    // The body of the kind='session' memory row `session_id` (nullopt: no
    // such row). Prepare/bind/step errors come back unchanged.
    [[nodiscard]] std::expected<std::optional<std::string>, Error> find_session_memory_body(Database& db, std::string_view session_id);

    // A memory's scope for recall's workspace filter: its workspace's slug
    // ("" for none) and whether it carries a repo. nullopt on ANY failure or
    // a missing row (the caller drops such a hit, as before).
    struct MemoryScopeRow
    {
        std::string workspace_slug;
        bool has_repo = false;
    };
    [[nodiscard]] std::optional<MemoryScopeRow> find_memory_scope(Database& db, std::string_view memory_id);
} // namespace kaarne::Storage
