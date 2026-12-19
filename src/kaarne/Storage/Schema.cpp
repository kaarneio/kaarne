// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Storage/Schema.hpp"
#include "kaarne/Env.hpp"
#include "kaarne/LogPath.hpp"
#include "kaarne/Storage/BlobStore.hpp"
#include "kaarne/Storage/DeliveryAttemptSchema.hpp"
#include "kaarne/Storage/FileLineIndex.hpp"
#include "kaarne/Storage/PathNormalize.hpp"
#include "kaarne/Storage/PgSchema.hpp"
#include "kaarne/Storage/RolePolicySchema.hpp"
#include "kaarne/Storage/RolePolicyStore.hpp"
#include "kaarne/Storage/SearchIndex.hpp"
#include "kaarne/Storage/Statement.hpp"
#include "kaarne/Storage/TranscriptEvents.hpp"
#include "kaarne/Storage/WorkChangeCounter.hpp"
#include "kaarne/Storage/WorkspaceStore.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <format>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace kaarne::Storage
{
    namespace
    {
        // Historical/current split (idea from bitloops' Relational Schema,
        // implemented clean-room): `symbol`/`symbol_occurrence` and
        // `edge`/`edge_current` are append-only truth vs. the denormalized
        // hot-path projection every query actually hits. `memory` uses
        // `superseded_by IS NULL` instead of a second table — memories are
        // low-cardinality, a view over one table is enough.
        //
        // FTS5: deliberately STANDALONE tables (own copy of the indexed
        // text, not `content=`/`content_rowid=` external-content mode) —
        // external content requires the content table's columns to line up
        // with the FTS5 table's declared columns by *position*, not name,
        // which would force `symbol_current`/`memory`'s column order to
        // bend around FTS5's needs. A standalone table costs one extra copy
        // of a few short text fields and avoids that fragility entirely;
        // `symbol_id`/`memory_id` are UNINDEXED join keys back to the real
        // row, populated by whichever code writes the row (SymbolStore/
        // MemoryStore, not designed in this step).
        constexpr std::string_view kSchemaDdl = R"sql(
            CREATE TABLE kaarne_meta (
                key   TEXT PRIMARY KEY,
                value TEXT
            );

            CREATE TABLE workspace (
                workspace_id INTEGER PRIMARY KEY,
                slug         TEXT NOT NULL UNIQUE,
                label        TEXT,
                -- v78:
                -- off by default (self-close still allowed) -- when 1, a
                -- session closing a task whose own spawn/worked_in origin
                -- IS that task (WorkStore.hpp's own work_link "spawned"/
                -- "worked_in" precedent) is refused with a message telling
                -- the worker to report to its lead instead of closing.
                -- Modeled as a plain column, same convention as repo.
                -- auto_repair just above the fold -- one boolean toggle per
                -- entity, not a generic settings table (no such table
                -- exists yet).
                refuse_self_close_tasks INTEGER NOT NULL DEFAULT 0
            );

            CREATE TABLE principal (
                principal_id INTEGER PRIMARY KEY,
                slug         TEXT NOT NULL UNIQUE,
                label        TEXT,
                token_sha256 TEXT NOT NULL UNIQUE,
                is_admin     INTEGER NOT NULL DEFAULT 0,
                created_at   TEXT,
                revoked_at   TEXT
            );

            CREATE TABLE workspace_member (
                workspace_id INTEGER NOT NULL REFERENCES workspace(workspace_id),
                principal_id INTEGER NOT NULL REFERENCES principal(principal_id),
                role         TEXT NOT NULL DEFAULT 'contributor' CHECK(role IN ('viewer', 'contributor', 'maintainer')),
                PRIMARY KEY(workspace_id, principal_id)
            );

            -- One-directional, non-transitive.
            -- from_workspace_id "sees into" to_workspace_id (e.g. a project
            -- workspace linking to its vault workspace), not the reverse,
            -- and a chain A->B->C never implies A->C -- search/graph read
            -- expansion walks exactly the rows stored here,
            -- no closure computed. Admin-only to create/remove (ruled), so
            -- no created_by role check lives here -- the API route enforces
            -- it before calling create_workspace_link.
            CREATE TABLE workspace_link (
                from_workspace_id INTEGER NOT NULL REFERENCES workspace(workspace_id),
                to_workspace_id   INTEGER NOT NULL REFERENCES workspace(workspace_id),
                created_by        INTEGER REFERENCES principal(principal_id),
                created_at        TEXT,
                PRIMARY KEY(from_workspace_id, to_workspace_id),
                CHECK(from_workspace_id != to_workspace_id)
            );

            CREATE TABLE repo (
                repo_id      INTEGER PRIMARY KEY,
                root_path    TEXT NOT NULL UNIQUE,
                label        TEXT,
                workspace_id INTEGER REFERENCES workspace(workspace_id),
                -- v17: when 1, the digest heartbeat
                -- may spawn a scoped background re-index over this repo's
                -- detected-stale + dirty-marked paths instead of only
                -- telling the agent. Off by default (owner-ruled: default
                -- eventually, but the dogfood journal decides when the
                -- detection has earned that trust); flipped per repo via
                -- `kaarne --set-auto-repair`.
                auto_repair  INTEGER NOT NULL DEFAULT 0,
                -- v20: where this repo lives on THIS machine —
                -- normalized absolute path, set by the first
                -- index(action="directory") run. file/symbol paths are
                -- repo-RELATIVE from v20 on (the ingest channel's
                -- convention, which the local indexer converges on);
                -- every local-disk feature (staleness stats, dirty-mark
                -- inference, walks) joins local_root + relative path.
                -- NULL honestly: a server holding remotely-ingested repos
                -- has no local disk root and those features don't apply.
                local_root   TEXT,
                -- v60: the
                -- resolved BuildProfile JSON, cached here so
                -- resolve_and_cache_build_profile only ever walks this
                -- repo's markers/`.kaarne/build.json` once. NULL honestly:
                -- never resolved yet (no local checkout, or predates this
                -- migration) — RepoStore stores/reads this column
                -- verbatim, never parses it (Storage stays JSON-free).
                build_profile_json TEXT
            );

            CREATE TABLE blob (
                blob_id  TEXT PRIMARY KEY,
                byte_len INTEGER NOT NULL,
                content  BLOB
            );

            CREATE TABLE file (
                file_id INTEGER PRIMARY KEY,
                repo_id INTEGER NOT NULL REFERENCES repo(repo_id),
                path    TEXT NOT NULL,
                UNIQUE(repo_id, path)
            );

            CREATE TABLE file_state (
                file_id            INTEGER PRIMARY KEY REFERENCES file(file_id),
                blob_id            TEXT REFERENCES blob(blob_id),
                language           TEXT,
                analysis_mode      TEXT,
                classification_why TEXT,
                parse_had_error    INTEGER,
                indexed_at         TEXT,
                -- v14: the on-disk stat snapshot captured
                -- when content was read from disk (see Storage::FileStat's
                -- own comment for units and the stat-before-read rule).
                -- NULL = "unknown, a staleness check must hash content to
                -- decide" — true for caller-provided content (MCP `index`),
                -- remote ingest, and every row older than v14.
                mtime              INTEGER,
                size               INTEGER,
                -- v99: the line count of
                -- the content index_file stored (newline count, +1 for a
                -- non-empty final line with no newline). NULL = unknown --
                -- binary content (a NUL byte), or a row indexed before v99
                -- until its next index; NEVER 0 for "don't know" (0 is an
                -- empty file).
                line_count         INTEGER
            );
        )sql"
        // Split into two adjacent (concatenated) raw literals purely for
        // MSVC's C2026 ~16 KB single-literal limit — one logical DDL
        // string, no semantic boundary here.
        R"sql(
            CREATE TABLE symbol (
                symbol_id      TEXT PRIMARY KEY,
                repo_id        INTEGER NOT NULL REFERENCES repo(repo_id),
                path           TEXT NOT NULL,
                kind           TEXT NOT NULL,
                name           TEXT,
                qualified_name TEXT,
                signature      TEXT, -- declarator+params with the body cut off (see SymbolStore's strip_body) — human-readable, distinct from signature_hash which only ever hashes this same text for symbol_id
                first_seen_at  TEXT
            );

            -- v57: repo-scoped symbol lookups (Storage/Search.cpp's
            -- repo-scoped search, and any other `WHERE repo_id = ?`) were
            -- doing a full SCAN symbol — confirmed by the capacity audit's
            -- EXPLAIN QUERY PLAN. Cheap at
            -- today's row counts, but it's O(every symbol in the shared
            -- DB across every repo), not O(this repo's own symbols).
            CREATE INDEX symbol_repo_idx ON symbol(repo_id);

            CREATE TABLE symbol_occurrence (
                occurrence_id INTEGER PRIMARY KEY,
                symbol_id     TEXT NOT NULL REFERENCES symbol(symbol_id),
                blob_id       TEXT NOT NULL REFERENCES blob(blob_id),
                start_line    INTEGER NOT NULL,
                end_line      INTEGER NOT NULL,
                start_byte    INTEGER NOT NULL,
                end_byte      INTEGER NOT NULL,
                body_hash     TEXT NOT NULL,
                observed_at   TEXT,
                UNIQUE(symbol_id, blob_id)
            );

            CREATE TABLE symbol_current (
                symbol_id        TEXT PRIMARY KEY REFERENCES symbol(symbol_id),
                file_id          INTEGER NOT NULL REFERENCES file(file_id),
                path             TEXT NOT NULL,
                kind             TEXT NOT NULL,
                name             TEXT,
                qualified_name   TEXT,
                signature        TEXT,
                parent_symbol_id TEXT REFERENCES symbol(symbol_id),
                start_line       INTEGER NOT NULL,
                end_line         INTEGER NOT NULL,
                start_byte       INTEGER NOT NULL,
                end_byte         INTEGER NOT NULL,
                blob_id          TEXT NOT NULL REFERENCES blob(blob_id),
                body_hash        TEXT NOT NULL,
                updated_at       TEXT,
                entity_id        TEXT -- shared by a declaration and its definition once resolve_entity_ids pairs them; NULL until resolved, and NULL forever for an ambiguous group (see SymbolStore's resolve_entity_ids)
            );

            -- v62: CallResolve.cpp's resolve_one
            -- (every 'calls'/'inherits'/'imports' rung 1/3 candidate lookup)
            -- queries symbol_current by qualified_name/name, repo-wide, on
            -- EVERY unresolved edge -- with no index on either column this
            -- was a full table SCAN per edge, the dominant cost behind M1's
            -- real 49-52s production sqlite-write-hold incidents (label
            -- "CallResolve.cpp:281") and, empirically, still enough to
            -- starve a concurrent writer for seconds even after this same
            -- task's own per-file transaction chunking. file_id is indexed too: the new per-file
            -- chunk queries (SymbolStore.hpp's list_symbol_file_ids and the
            -- *_for_file resolvers this task adds) filter by file_id, a
            -- query shape that never existed before this task's own
            -- chunking and had nothing to index against previously. Same
            -- "CREATE INDEX IF NOT EXISTS, purely additive" precedent as
            -- v57's symbol_repo_idx/memory_workspace_idx/etc. just above --
            -- no data changes, safe to add to any existing database.
            CREATE INDEX symbol_current_qualified_name_idx ON symbol_current(qualified_name);
            CREATE INDEX symbol_current_name_idx ON symbol_current(name);
            CREATE INDEX symbol_current_file_id_idx ON symbol_current(file_id);

            CREATE TABLE edge (
                edge_id        INTEGER PRIMARY KEY,
                src_symbol_id  TEXT NOT NULL REFERENCES symbol(symbol_id),
                dst_symbol_id  TEXT REFERENCES symbol(symbol_id),
                dst_unresolved TEXT,
                kind           TEXT NOT NULL,
                first_seen_at  TEXT,
                UNIQUE(src_symbol_id, dst_symbol_id, kind)
            );

            CREATE TABLE edge_current (
                src_symbol_id TEXT NOT NULL REFERENCES symbol(symbol_id),
                dst_symbol_id TEXT REFERENCES symbol(symbol_id),
                kind          TEXT NOT NULL,
                call_count    INTEGER, -- NULL for every kind except 'calls' ("doesn't apply", not "counted zero") — maintained by resolve_call_edges, which sees every call site per resolved pair
                PRIMARY KEY(src_symbol_id, dst_symbol_id, kind)
            );

            -- Lifecycle note: edge's own UNIQUE(src, dst,
            -- kind) does not dedup unresolved rows (dst_symbol_id IS NULL —
            -- SQLite treats every NULL as distinct for UNIQUE purposes), so
            -- re-running index on unchanged content would otherwise
            -- multiply unresolved 'calls' edges without bound. Deliberately
            -- NOT a partial index scoped to "WHERE dst_symbol_id IS NULL"
            -- (an earlier version of this migration was): dst_unresolved
            -- stays populated even AFTER resolve_call_edges fills in
            -- dst_symbol_id (an honest record of what was actually
            -- written at parse time) — a partial index
            -- would stop guarding a row the moment it resolves, so a LATER
            -- re-index of unchanged content could insert a genuine
            -- duplicate the partial index can no longer see. A full
            -- index on (src, dst_unresolved, kind), covering every 'calls'
            -- row regardless of resolution status, is what's actually
            -- correct — 'contains' edges (dst_unresolved always NULL) never
            -- collide with each other under it, since SQL UNIQUE treats
            -- every NULL as distinct from every other NULL.
            CREATE UNIQUE INDEX edge_call_dedup ON edge(src_symbol_id, dst_unresolved, kind);

            -- File-level 'includes' edges, deliberately a
            -- SEPARATE table from edge/edge_current rather than forcing a
            -- symbol_id-shaped identity onto something that isn't a
            -- symbol. Unlike 'calls', an include's resolution is
            -- deterministic (a #include path either matches a real file
            -- in this repo or it doesn't — no ambiguity ladder, no
            -- separate resolution pass needed), so this is CURRENT-only:
            -- re-indexing a file deletes and re-derives its own rows in
            -- the same transaction, matching clear_current_state's own
            -- discipline for the symbol-keyed tables. dst_file_id NULL
            -- means unresolved (a system include, or a quoted include
            -- that doesn't match anything in this repo) — include_text
            -- (the raw, delimited text) stays either way, an honest
            -- record of what was actually written.
            CREATE TABLE file_include (
                src_file_id  INTEGER NOT NULL REFERENCES file(file_id),
                dst_file_id  INTEGER REFERENCES file(file_id),
                include_text TEXT NOT NULL,
                PRIMARY KEY(src_file_id, include_text)
            );

            -- v19: the append-only file-version trail —
            -- "which blobs has this file had," written alongside every
            -- file_state upsert (IndexFile.cpp, same transaction). The
            -- (file_id, blob_id) PK means a revert to earlier content
            -- doesn't get a second row: this answers "which versions,"
            -- not "the full edit sequence" (a different table and a
            -- different doc, per 21's own scope line). Pre-migration
            -- versions stay reachable through the symbol_occurrence
            -- derivation (file_history's `derived` rows) — honestly
            -- labeled, never backfilled here with timestamps nothing
            -- recorded.
            CREATE TABLE file_blob_history (
                file_id     INTEGER NOT NULL REFERENCES file(file_id),
                blob_id     TEXT NOT NULL REFERENCES blob(blob_id),
                observed_at TEXT,
                PRIMARY KEY(file_id, blob_id)
            );

            CREATE TABLE extraction (
                blob_id           TEXT NOT NULL REFERENCES blob(blob_id),
                language          TEXT NOT NULL,
                runtime_version   TEXT NOT NULL,
                grammar_version   TEXT NOT NULL,
                extractor_version INTEGER NOT NULL,
                had_error         INTEGER NOT NULL,
                symbol_count      INTEGER NOT NULL,
                extracted_at      TEXT,
                PRIMARY KEY(blob_id, language, runtime_version, grammar_version, extractor_version)
            );

            -- 'session' joins the kind CHECK — a thin,
            -- automatic record of a Claude Code session touching this
            -- repo (SessionEnd hook) or a richer agent-authored "where we
            -- left off" summary (guidance, not enforced here). Nothing
            -- else about this table changes for it: visibility,
            -- workspace/repo scoping, export/import, and search all work
            -- unchanged (kept true by
            -- construction rather than by special-casing the kind
            -- anywhere in this schema). Two conventions live at the
            -- CALL SITE, not the DB, since neither is a data-integrity
            -- rule worth a CHECK: hook-written session records default to
            -- `visibility = 'private'` (a teammate's warm start shouldn't
            -- list someone else's sessions — agent-authored summaries
            -- stay 'workspace' like ordinary memories), and kind='session'
            -- rows are never embedded (they're log-shaped and
            -- recency-queried, not the kind of content semantic search
            -- over `embedding` benefits from — skipping keeps the
            -- latency-sensitive SessionEnd hook call fast and the vector
            -- set clean; owner-ruled, revisit as an option later if that
            -- changes).
            CREATE TABLE memory (
                memory_id     TEXT PRIMARY KEY,
                kind          TEXT NOT NULL CHECK(kind IN ('fact','decision','lesson','preference','session')),
                scope         TEXT,
                title         TEXT NOT NULL,
                body          TEXT NOT NULL,
                created_at    TEXT,
                source        TEXT,
                superseded_by TEXT REFERENCES memory(memory_id),
                repo_id       INTEGER REFERENCES repo(repo_id),
                workspace_id  INTEGER REFERENCES workspace(workspace_id),
                author_id     INTEGER REFERENCES principal(principal_id),
                visibility    TEXT NOT NULL DEFAULT 'workspace' CHECK(visibility IN ('private', 'workspace')),
                -- Closed importance enum, 0=low 1=normal 2=high
                -- 3=critical — an int, not an open 0-100 scale (a 4-point
                -- enum forces an actual decision per remember call). Kept
                -- LAST in the column list so a fresh-created table and a
                -- v10->v11 ALTER-migrated one agree on column order.
                importance    INTEGER NOT NULL DEFAULT 1 CHECK(importance BETWEEN 0 AND 3)
            );

            -- v57: same full-SCAN finding
            -- as symbol_repo_idx above, for memory's own workspace/repo
            -- scoping (Storage/Search.cpp's `IN (SELECT memory_id FROM
            -- memory WHERE repo_id = ? OR repo_id IS NULL)` and every
            -- workspace-scoped memory listing).
            CREATE INDEX memory_workspace_idx ON memory(workspace_id);
            CREATE INDEX memory_repo_idx ON memory(repo_id);

            CREATE TABLE memory_link (
                memory_id   TEXT NOT NULL REFERENCES memory(memory_id),
                target_kind TEXT NOT NULL,
                target_id   TEXT NOT NULL,
                relation    TEXT NOT NULL,
                PRIMARY KEY(memory_id, target_kind, target_id, relation)
            );
        )sql"
        // Split into two adjacent literals mid-DDL: MSVC caps a SINGLE
        // string literal at ~16k chars (C2026), which this schema outgrew
        // at v18. Concatenation happens at compile time — still one
        // string_view, still one db.execute call.
        R"sql(
            -- v18 — work tracking: two entities, not
            -- ContextStream's four. `plan` is the container (reasoning
            -- stays in a vault doc; doc_path is a plain nullable path
            -- string, NOT a live vault dependency — rows never sync back
            -- to docs, and quick plans need no doc at all). `task` is the
            -- atom: a "todo" is a task with plan_id NULL, which is the
            -- entirety of ContextStream's separate Todos feature; a
            -- ticket-flavored `kind` column was left OUT (adding a
            -- column later is a cheap migration, removing ceremony later
            -- is impossible). Status vocabularies deliberately differ
            -- because `superseded` is meaningless for an
            -- atom, `blocked` meaningless for a container. Status lives
            -- ONLY here — never in doc frontmatter (the stale-frontmatter
            -- bug class the Status Ledger exists to work around dies by
            -- construction). priority mirrors memory.importance verbatim
            -- (a closed 4-point enum forces an actual decision;
            -- DEFAULT 1 = normal). No DEFAULT on either status column for
            -- the same reason memory.kind has none: the store always binds
            -- it explicitly. WorkStore enforces the transition rules the
            -- schema can't express (e.g. `blocked` requires a `blocks`
            -- link or a note).
            -- goal (v21) and goal_stage (v26) live in
            -- kGoalDdl / kGoalStageDdl (v101): one DDL string
            -- per table, shared by the fresh-create path and the v101
            -- rebuild. plan/task below reference them by name; SQLite
            -- resolves an FK's parent at DML time, not at CREATE time.

            CREATE TABLE plan (
                plan_id       TEXT PRIMARY KEY,
                workspace_id  INTEGER NOT NULL REFERENCES workspace(workspace_id),
                repo_id       INTEGER REFERENCES repo(repo_id),
                title         TEXT NOT NULL,
                summary       TEXT,
                status        TEXT NOT NULL CHECK(status IN ('draft','active','done','superseded','abandoned')),
                superseded_by TEXT REFERENCES plan(plan_id),
                doc_path      TEXT,
                author_id     INTEGER REFERENCES principal(principal_id),
                created_at    TEXT,
                updated_at    TEXT,
                -- v21: at-most-one goal membership — milestone
                -- semantics, a feature ships in one release; descoping
                -- v1 -> v2 is one UPDATE. Kept AFTER the original columns
                -- (the v11 column-order lesson) alongside importance.
                goal_id       TEXT REFERENCES goal(goal_id),
                -- v21: how much this plan matters WITHIN its
                -- tier — the same closed 4-point enum as memory.importance
                -- and task.priority (third consumer). The goal supplies
                -- "is its tier's moment now": effective importance at
                -- ranking time = stored +1 tier while the plan's goal is
                -- current, computed, never written back.
                importance    INTEGER NOT NULL DEFAULT 1 CHECK(importance BETWEEN 0 AND 3),
                -- v26: this plan's own default stage WITHIN
                -- its goal — nullable (most plans stay unstaged), and
                -- validated (WorkStore, not a CHECK — SQLite can't cross-
                -- reference goal_stage.goal_id against this row's own
                -- goal_id in a table CHECK) to name a stage belonging to
                -- the SAME goal this plan resolves to. Kept LAST, the
                -- v11/v22 column-order lesson.
                stage_id      TEXT REFERENCES goal_stage(stage_id)
            );

            -- v57: same full-SCAN finding
            -- as symbol_repo_idx above, for plan's workspace scoping
            -- (Storage/Search.cpp's repo-scoped plan lookup and
            -- Storage/WorkStore.cpp's workspace-scoped plan listing).
            CREATE INDEX plan_workspace_idx ON plan(workspace_id);
        )sql"
        // Split into two adjacent literals mid-DDL: MSVC caps a SINGLE
        // string literal at ~16k chars (C2026), which this segment outgrew
        // at v57 (the six new workspace/repo-scoped indexes pushed it over).
        // Concatenation happens at compile time — still one string_view,
        // still one db.execute call.
        R"sql(
            CREATE TABLE task (
                task_id      TEXT PRIMARY KEY,
                plan_id      TEXT REFERENCES plan(plan_id),
                workspace_id INTEGER NOT NULL REFERENCES workspace(workspace_id),
                repo_id      INTEGER REFERENCES repo(repo_id),
                title        TEXT NOT NULL,
                body         TEXT,
                status       TEXT NOT NULL CHECK(status IN ('pending','in_progress','blocked','done','cancelled','deferred')),
                priority     INTEGER NOT NULL DEFAULT 1 CHECK(priority BETWEEN 0 AND 3),
                ordinal      INTEGER,
                author_id    INTEGER REFERENCES principal(principal_id),
                created_at   TEXT,
                updated_at   TEXT,
                closed_at    TEXT,
                close_note   TEXT,
                -- v22: the override column — unset means "resolve
                -- through this task's plan.goal_id instead," read live at
                -- query time, never copied at creation.
                -- Kept AFTER the original columns, same v11 lesson as
                -- plan.goal_id above.
                goal_id      TEXT REFERENCES goal(goal_id),
                -- v26: the stage-override column, the SAME
                -- nullopt/empty/non-empty convention as goal_id above (a
                -- split task can diverge to a different stage within the
                -- same goal; a loose todo with its own goal_id can also
                -- carry its own stage_id directly, with nothing to
                -- inherit from). Validated (WorkStore) to name a stage
                -- belonging to this task's OWN resolved goal, not
                -- necessarily its plan's raw goal_id. Kept LAST.
                stage_id     TEXT REFERENCES goal_stage(stage_id),
                -- v98: the execution variant key a
                -- launch for this task prefers (narrows a policy-key launch
                -- only; an explicit `variant` argument wins). NULL = none.
                preferred_variant TEXT
            );

            -- v57: same full-SCAN finding
            -- as symbol_repo_idx above, for task's workspace scoping
            -- (Storage/Search.cpp's repo-scoped task lookup and
            -- Storage/WorkStore.cpp's workspace-scoped task listing).
            CREATE INDEX task_workspace_idx ON task(workspace_id);

            -- v21: the question entity — the third work atom, by
            -- the status-vocabulary test (in_progress/blocked
            -- are meaningless for a question; no task carries an answer,
            -- an answerer, or proposed options). Agents pose, humans
            -- rule, and the ruling lands as structured data the next
            -- session's digest reads — the italics-in-markdown ritual's
            -- replacement. options_json is deliberately a JSON column,
            -- not a child table: write-once agent proposals that exist so
            -- the UI can render radios; never individually queried or
            -- linked. anchor is a doc-20 section qualified name for
            -- inline placement in the rendered plan doc; nullable.
            -- Lifecycle open -> answered | withdrawn only — a changed
            -- ruling is a re-answer, and ruling HISTORY lives in the
            -- superseded decision memories, where history already lives.
            CREATE TABLE question (
                question_id   TEXT PRIMARY KEY,
                plan_id       TEXT REFERENCES plan(plan_id),
                workspace_id  INTEGER NOT NULL REFERENCES workspace(workspace_id),
                repo_id       INTEGER REFERENCES repo(repo_id),
                title         TEXT NOT NULL,
                body          TEXT,
                options_json  TEXT,
                anchor        TEXT,
                status        TEXT NOT NULL CHECK(status IN ('open','answered','withdrawn')),
                priority      INTEGER NOT NULL DEFAULT 1 CHECK(priority BETWEEN 0 AND 3),
                answer        TEXT,
                chosen_option INTEGER,
                answered_by   INTEGER REFERENCES principal(principal_id),
                answered_at   TEXT,
                ordinal       INTEGER,
                author_id     INTEGER REFERENCES principal(principal_id),
                created_at    TEXT,
                updated_at    TEXT,
                -- The proposed-answers extension: which proposal, if any, this ruling accepted
                -- as-is — the attribution pointer back to whoever
                -- originally proposed it (question_proposal.
                -- author_id). NULL for every ruling that never touched a
                -- proposal (the untouched "just answer directly" path) or
                -- that synthesized its own text instead. Kept AFTER the
                -- original columns, the v11/v21 lesson.
                accepted_proposal_id TEXT REFERENCES question_proposal(proposal_id)
            );

            -- v57: same full-SCAN finding
            -- as symbol_repo_idx above, for question's workspace scoping
            -- (Storage/WorkStore.cpp's workspace-scoped question listing).
            CREATE INDEX question_workspace_idx ON question(workspace_id);

            -- The proposed-answers extension — the middle step between posing
            -- (question, open) and ruling (question.answer). Any
            -- Contributor may propose; N proposals can accumulate on one
            -- question before a Maintainer either accepts one verbatim
            -- (question.accepted_proposal_id points here) or writes an
            -- entirely new ruling that may or may not draw on them.
            -- Proposals are never edited or withdrawn in v1 — the
            -- question's own open/answered/withdrawn lifecycle is what
            -- closes the door on new ones (propose_answer refuses once the
            -- question stops being 'open'); history of "who suggested
            -- what" just sits here, write-once, same as a decision memory
            -- never being edited in place.
            CREATE TABLE question_proposal (
                proposal_id  TEXT PRIMARY KEY,
                question_id  TEXT NOT NULL REFERENCES question(question_id),
                workspace_id INTEGER NOT NULL REFERENCES workspace(workspace_id),
                body         TEXT NOT NULL,
                author_id    INTEGER REFERENCES principal(principal_id),
                created_at   TEXT
            );

            CREATE INDEX question_proposal_question_idx ON question_proposal(question_id);

            -- A NEW table mirroring memory_link's shape,
            -- not a widening of it — memory_link.memory_id's FK to memory
            -- is load-bearing (delete-cascade reasoning at
            -- MemoryStore.cpp's forget path) and repointing it buys
            -- nothing. owner_kind gets the one CHECK memory_link never
            -- needed because this table has two possible owners and no FK
            -- can span them. target_kind stays open like memory_link's
            -- (file/symbol/memory/session/commit/task/plan today; `file`
            -- targets reuse memory_link's path-glob convention,
            -- MemoryStore.hpp). v48 widened
            -- owner_kind to also admit 'session' -- orchestrator(action=
            -- "launch")'s own `session --spawned_by--> session` delegation
            -- link, a session for the first time owning a link instead of
            -- only ever being a target.
            CREATE TABLE work_link (
                owner_kind  TEXT NOT NULL CHECK(owner_kind IN ('plan','task','question','session')),
                owner_id    TEXT NOT NULL,
                target_kind TEXT NOT NULL,
                target_id   TEXT NOT NULL,
                relation    TEXT NOT NULL,
                PRIMARY KEY(owner_kind, owner_id, target_kind, target_id, relation)
            );

            -- work_edit_history (v24) lives in kWorkEditHistoryDdl
            -- (v101): shared by fresh-create and the v101
            -- rebuild that widened entity_kind by 'goal','stage'.
        )sql"
        // Second split point: the
        // v18 split just above this one grew past MSVC's ~16k single-
        // literal cap again as the work/goal/question tables
        // piled on — same fix, same reasoning, just one more piece.
        R"sql(
            -- The once-per-sitting
            -- guard behind `digest`'s hook wiring. Unrelated to `memory`
            -- entirely: this is hook-serving STATE (has this session
            -- already gotten its digest?), not a memory. SessionStart-
            -- triggered calls always serve and (re)mark unconditionally;
            -- UserPromptSubmit-triggered calls check this first and stay
            -- silent if already marked — the table is what lets a
            -- stateless-per-request Kaarne remember "already served" across
            -- calls within one sitting, and survives a kaarned restart
            -- mid-session (an in-memory guard would re-brief every open
            -- session on restart, which is the one thing this must not do).
            CREATE TABLE digest_served (
                session_id TEXT PRIMARY KEY,
                served_at  TEXT
            );

            -- `nudge`'s own throttle: once per session PER CATEGORY ("memory"/"search"),
            -- not once per session outright — a separate table from
            -- digest_served rather than a literal shared one, since
            -- digest_served's PRIMARY KEY(session_id) has no room for a
            -- second dimension (marking the memory-side nudge served would
            -- otherwise also suppress the search-side one). Same pattern,
            -- one more column.
            CREATE TABLE nudge_served (
                session_id TEXT NOT NULL,
                category   TEXT NOT NULL,
                served_at  TEXT,
                PRIMARY KEY(session_id, category)
            );

            -- The per-item ledger of which memory ids this
            -- session has already been shown (by digest's brief or
            -- recall's per-prompt hits), so recall never re-injects a
            -- memory the model already saw this sitting. digest_served
            -- above stays the once-per-sitting GATE and records no ids;
            -- this is a separate table for the same reason nudge_served
            -- is: digest_served's PRIMARY KEY(session_id) has no room
            -- for a second dimension.
            CREATE TABLE memory_served (
                session_id TEXT NOT NULL,
                memory_id  TEXT NOT NULL,
                served_by  TEXT NOT NULL CHECK(served_by IN ('digest','recall')),
                served_at  TEXT,
                PRIMARY KEY(session_id, memory_id)
            );

            -- v15 — the per-prompt staleness notice's
            -- count guard: the last changed+missing total this session
            -- was told about (ruled cadence: the notice re-fires only
            -- when the count GROWS, mirroring the ContextStream behavior
            -- the owner found useful rather than annoying). Same
            -- served-table family as digest_served above; a count column
            -- instead of a bare gate because "grew since last told" needs
            -- the previous number, not just "was told once."
            CREATE TABLE stale_notice_served (
                session_id  TEXT PRIMARY KEY,
                stale_count INTEGER NOT NULL,
                served_at   TEXT
            );

            -- v16 — the mark-dirty set: the post-edit hook records "this path changed" as
            -- one cheap idempotent row via index(action="dirty");
            -- draining is someone else's job — a full directory index
            -- clears its repo's rows as a side effect (it re-hashed
            -- everything anyway), and R3's auto-repair heartbeat will
            -- spawn a scoped job over exactly these rows, clearing them
            -- on COMPLETION (a killed server mid-job must leave the
            -- marks). Upsert on re-mark just refreshes marked_at.
            CREATE TABLE dirty_path (
                repo_id   INTEGER NOT NULL REFERENCES repo(repo_id),
                path      TEXT NOT NULL,
                marked_at TEXT,
                PRIMARY KEY(repo_id, path)
            );

            CREATE TABLE embedding (
                owner_kind     TEXT NOT NULL,
                owner_id       TEXT NOT NULL,
                representation TEXT NOT NULL,
                model          TEXT NOT NULL,
                dim            INTEGER NOT NULL,
                vec            BLOB NOT NULL,
                source_hash    TEXT NOT NULL,
                created_at     TEXT,
                PRIMARY KEY(owner_kind, owner_id, representation, model)
            );

            -- The four FTS tables (symbol_fts, memory_fts, work_fts,
            -- file_line_fts) belong to the search engine: ensure_schema runs
            -- search_index(db).create_tables(db) right after this script
            -- (SQLite's DDL moved verbatim to
            -- Fts5SearchIndex::create_tables).

            -- v25 — the Journal: an
            -- append-only friction/usability log, deliberately shaped
            -- OPPOSITE to `memory` (supersede-on-write, one current
            -- version per topic) and to work's doc-40 real mutability —
            -- many timestamped rows accumulate under one named subject
            -- over time, and NONE of them are ever superseded, edited, or
            -- deleted. `journal` is the named subject/container (a title
            -- like "Tool Usability"); `journal_entry` is one immutable
            -- note appended under it. Deliberately no *_fts table, no
            -- embedding rows, and no memory_link target_kind naming it
            -- (work_link's OWN target_kind can, as of this plan's follow-up
            -- work — see WorkStore.hpp's own comment — but only as an
            -- opaque id reference, never content) — the whole point (unlike
            -- `memory.kind='session'`,
            -- which is merely excluded-BY-DEFAULT from search, reachable
            -- via `kinds:["session"]`) is that journal content is
            -- genuinely unREACHABLE by `digest`/`recall`/`search` in every
            -- mode, not filtered out of them — see JournalStore.hpp's own
            -- header comment and journal_tool_test.cpp's exclusion tests,
            -- the actual regression coverage for that guarantee. No
            -- update path at all (not even the edit-history trail —
            -- title/summary/body have all gained real mutability
            -- recently; a journal entry is the one thing that should NOT)
            -- and no DELETE — append_entry (JournalStore.cpp) is the only
            -- write past creation.
            CREATE TABLE journal (
                journal_id   TEXT PRIMARY KEY,
                workspace_id INTEGER NOT NULL REFERENCES workspace(workspace_id),
                title        TEXT NOT NULL,
                author_id    INTEGER REFERENCES principal(principal_id),
                created_at   TEXT
            );

            -- Deliberately no UNIQUE(workspace_id, title): create_journal
            -- never refuses a duplicate title outright (a title is a
            -- free-text subject name, not an identity), so
            -- resolve_journal_id can genuinely find more than one match —
            -- that's the "ambiguous" error case JournalStore.hpp's own
            -- comment describes, surfaced at the store layer rather than
            -- prevented by a constraint.
            CREATE TABLE journal_entry (
                entry_id    TEXT PRIMARY KEY,
                journal_id  TEXT NOT NULL REFERENCES journal(journal_id),
                body        TEXT NOT NULL,
                created_at  TEXT,
                author_id   INTEGER REFERENCES principal(principal_id)
            );

            CREATE INDEX journal_entry_journal_idx ON journal_entry(journal_id, created_at);
        )sql"
        // Adjacent string-literal concatenation (a plain C++ lexer rule,
        // not a runtime cost — the two literals become one string before
        // kSchemaDdl's std::string_view is even constructed): this split
        // exists purely because MSVC caps a single raw string literal at
        // 65535 bytes (C2026), and the schema DDL crossed that line once
        // v27-v29's tables (agent_session, agent_transcript_event,
        // provider, role_default) landed in the same session. Split here
        // (the v26/journal_entry boundary) because it was the tip of the
        // DDL before today's growth — an arbitrary-but-stable seam, not a
        // semantic one; move it further down if growth ever crosses the
        // limit again.
        R"sql(
            -- The session-identity design, co-designed with agent_session as
            -- a work-graph citizen: a Kaarne-native session identity, independent of
            -- whichever harness ran it. session_id is the SAME shape as
            -- every other Kaarne entity id (lower(hex(randomblob(16)))) —
            -- a plain opaque string, never the harness's own concept.
            -- external_session_id is the OPTIONAL cross-reference to that
            -- harness concept (e.g. Claude Code's own ${session_id}) —
            -- NULL until/unless it becomes known, not a join key anything
            -- here depends on.
            --
            -- Deliberately NOT a replacement for memory.kind='session'
            -- rows — that table is untouched, and stays the OTHER half
            -- of "sessions": a thin, hook-written breadcrumb of a
            -- Claude-Code session that happened to touch this repo,
            -- log-shaped and never embedded, listed read-only on the
            -- Orchestrator board ("hook-captured
            -- external sessions: read-only from v0"). agent_session is
            -- the half Kaarne itself spawns and supervises (AgentProcess,
            -- ProcessSupervisor.hpp) — full lifecycle, reachable via the
            -- work graph.
            --
            -- status mirrors Orchestrator::AgentProcess::ProcessStatus
            -- verbatim (running/exited/killed) — no invented
            -- 'queued'/'failed' vocabulary: v0 is LOCAL-only and a row is
            -- only ever created once AgentProcess::spawn has already
            -- succeeded, so there's no legitimate "born queued" state yet
            -- (a shared-DB launch-request queue is a SEPARATE future table,
            -- not this one —
            -- this row's life begins at spawn, not at request).
            --
            -- Provenance (the three-origin model — born from
            -- a plan/task, from a question, or from nothing/ad-hoc) is
            -- DELIBERATELY not a column here: work_link already lists
            -- "session" as an allowed target_kind (WorkStore.hpp's own
            -- comment), so a plan/task/question's birth of a session is
            -- one work_link row (owner_kind='plan'|'task'|'question',
            -- target_kind='session', target_id=this row's session_id,
            -- relation='spawned') — reusing list_backlinks/backlink_counts
            -- for free instead of inventing a second linking mechanism.
            -- Zero such rows = ad-hoc, a first-class supported state (the
            -- ruling's own "not an error path"), the same convention as
            -- task.plan_id IS NULL meaning a parentless todo.
            --
            -- runner names which machine executed/will execute this
            -- (NULL/'local' in v0 — shaped, not built, for remote
            -- attachment per the runner-topology ruling: LOCAL/REMOTE is a
            -- target picker, not two systems). harness names which
            -- CLI/provider (e.g. 'claude-code') — informational only, no
            -- CHECK (the harness abstraction owns the real
            -- vocabulary, not yet built).
            CREATE TABLE agent_session (
                session_id          TEXT PRIMARY KEY,
                workspace_id        INTEGER NOT NULL REFERENCES workspace(workspace_id),
                repo_id             INTEGER REFERENCES repo(repo_id),
                external_session_id TEXT,
                harness             TEXT,
                runner              TEXT,
                status              TEXT NOT NULL CHECK(status IN ('running', 'exited', 'killed', 'sleeping')),
                title               TEXT,
                author_id           INTEGER REFERENCES principal(principal_id),
                created_at          TEXT,
                updated_at          TEXT,
                closed_at           TEXT,
                exit_code           INTEGER,
                -- v30: the launch settings actually passed to the harness
                -- command line at spawn (all optional — NULL means the
                -- flag was omitted and the CLI used its own default).
                -- Recorded so the composer can SHOW a session's real
                -- settings instead of resetting to blank every open.
                model               TEXT,
                permission_mode     TEXT,
                effort              TEXT,
                -- v31: the resolved working directory this session was
                -- actually launched into (post repo_id/home-dir/umbrella
                -- fallback resolution) — resume's own handle back to the
                -- same place, since repo_id alone can't reconstruct an
                -- explicit-workingDir launch that had no repo at all.
                working_dir         TEXT,
                -- v37, renamed v38: session-
                -- lifetime endpoint binding; every respawn reapplies it.
                -- NULL = ambient-default launch. Not an FK on purpose —
                -- resume must fail honestly if the endpoint is gone, not
                -- lose its binding to a cascade.
                endpoint_id         TEXT,
                -- v41: session-lifetime
                -- CREDENTIAL binding, the third lock alongside
                -- endpoint_id (WHERE) and harness (HOW) — AS WHOM this
                -- session authenticates. NULL = no explicit credential
                -- chosen (the legacy ambient/endpoint-keyed-secret path
                -- predating this task). Not an FK, same reasoning as
                -- endpoint_id: resume must fail honestly if the
                -- credential is gone, not lose its binding to a cascade.
                credential_id       TEXT,
                -- v46: tags a session spawned from the
                -- right-rail quick-chat tenant (quickChatTenant.js),
                -- orthogonal to origin (work_link's owner_kind/owner_id
                -- provenance edge) -- a quick chat has no plan/task/
                -- question behind it at all, so this is NOT a fourth
                -- owner_kind value; stretching that CHECK to admit
                -- "quick" would conflate "which work item this came
                -- from" with "which UI surface spawned it," two
                -- different questions. Board default view filters these
                -- out ("filtered from the default board
                -- view with a toggle, rows/transcripts persist").
                is_quick            INTEGER NOT NULL DEFAULT 0 CHECK(is_quick IN (0, 1)),
                -- v49: which agent_profile
                -- (below) launched this session, by NAME not id (a profile
                -- can be edited/deleted after the fact; the name a lead
                -- actually asked for at launch time is the honest record,
                -- same "resolved once, never re-resolved" spirit as
                -- endpoint_id/credential_id above). NULL = an ad-hoc/raw-
                -- args launch that named no role.
                role                TEXT,
                -- v56: REAL incremental counters, bumped by the SSE
                -- relay's own drain path (ApiRoutes.cpp's GET .../events
                -- route, via kaarne::Mcp::sync_agent_session_counters) each
                -- time it persists a new transcript chunk -- NEVER
                -- recomputed by an on-demand full rescan (that was the
                -- rejected alternative). turn_count/tool_call_count
                -- count "type":"result" lines / tool_use blocks seen so
                -- far; files_touched is the distinct-file-path count,
                -- backed by agent_session_touched_file below (a plain
                -- integer here would either need a rescan to dedupe or
                -- risk overcounting a file touched more than once).
                -- counters_synced_event_id is bookkeeping, not a
                -- user-facing counter: the agent_transcript_event cursor
                -- through which these three are already accounted for,
                -- letting the next drain tick read only the DELTA rather
                -- than replaying the session's whole history — see
                -- TranscriptCounters.cpp's own header comment for the full
                -- "why a cursor, not a full rescan, and why it can rewind"
                -- reasoning. All default 0 = the honest backfill for a
                -- brand-new session with no transcript yet; the v56
                -- migration below backfills every PRE-EXISTING session's
                -- real totals once.
                turn_count               INTEGER NOT NULL DEFAULT 0,
                tool_call_count          INTEGER NOT NULL DEFAULT 0,
                files_touched            INTEGER NOT NULL DEFAULT 0,
                counters_synced_event_id INTEGER NOT NULL DEFAULT 0,
                -- v59: the spawned child's OS process id,
                -- recorded right after AgentProcess::spawn succeeds (see
                -- AgentSessionStore::set_os_pid's own header comment). The
                -- root-cause finding was that a row whose
                -- owning registry becomes unreachable (a stale/absent
                -- daemon proxy, or a scoping gap) had NO fallback
                -- identifier at all -- nothing but session_id, which no OS
                -- API can act on. This is that fallback: a LAST-RESORT
                -- recovery handle for Storage::stop_by_pid, never the
                -- primary stop path (AgentSessionRegistry's own in-memory
                -- handle stays primary whenever it's reachable). NULL for
                -- every pre-v59 row (unrecoverable by pid, exactly as
                -- before this task) and for a row created by a caller that
                -- never wires the write-back through (best-effort, not a
                -- NOT NULL guarantee). Deliberately left populated after
                -- the process exits too (history, per this column's own
                -- write-site comment) -- `status` is what says whether the
                -- row is live, not whether this column happens to be set.
                os_pid                   INTEGER,
                -- v61: denormalized mirror of the LATEST
                -- session_report row for this session (SessionReportStore.
                -- cpp already persists the full report durably;
                -- create_session_report is a separate, append-only,
                -- multi-row table by design). orchestrator(action="wait")
                -- needs a single cheap column to read per poll tick without
                -- an extra query per session_id, and a lead re-issuing
                -- `wait` later (even after this row went stale) needs a
                -- durable "did this session ever report" answer that
                -- survives a kaarned restart — an in-memory registry flag
                -- would not. NULL = orchestrator(action="report") has never
                -- been called for this session. Written by
                -- set_session_reported (AgentSessionStore.cpp), called
                -- from handle_orchestrator_report_action right alongside
                -- the create_session_report insert — best-effort, same
                -- "the report itself already durably landed either way"
                -- discipline link_questions_raised_by's own comment
                -- (ToolsWork.cpp) uses for its own side-effect write.
                reported_at              TEXT,
                report_outcome           TEXT,
                -- v63 -- mirrors the launching
                -- agent_profile's own enable_permission_prompts (or an
                -- explicit `enablePermissionPrompts` launch/spawn override)
                -- for THIS session's whole lifetime, the same "recorded at
                -- birth, reapplied at resume" convention model/
                -- permission_mode/effort already follow just above. NULL/0
                -- for every pre-v63 row (the honest default: that row was
                -- launched before this opt-in existed, so it genuinely
                -- never got --permission-prompt-tool). Written by
                -- create_agent_session/resume_agent_session
                -- (AgentSessionStore.cpp) and read back by the /resume and
                -- interrupt-respawn routes (ApiRoutes.cpp) so a real "ask"
                -- rule match keeps surfacing a pending request across a
                -- respawn instead of silently reverting to false. Surfaced
                -- on the board/`orchestrator get` JSON as `permissionPrompts`
                -- (AgentSessionJson.cpp) -- the row is the truth a human
                -- reads, and a human can override it from the board.
                enable_permission_prompts INTEGER NOT NULL DEFAULT 0,
                -- v66 -- a per-session
                -- monotonically increasing counter, bumped by
                -- set_session_reported EVERY time orchestrator(action=
                -- "report") is called for this session (including a
                -- second/Nth report from the same session -- never
                -- rejected as a duplicate, SessionReportStore::
                -- create_session_report has no such check). Exists because
                -- reported_at above is written via sqlite's `datetime('now')`,
                -- which is SECOND-resolution: a `wait` call and a `report`
                -- landing inside the same wall-clock second (an ordinary
                -- occurrence, not an edge case -- a lead sending a
                -- correction then immediately calling `wait` is exactly
                -- this shape) would compare EQUAL as strings, so a plain
                -- `reportedAt > waitStartedAt` timestamp check could
                -- silently fail to observe a genuinely new report. An
                -- integer seq has no such collision window.
                -- orchestrator(action="wait")'s default `until="report"`
                -- now captures each watched session's report_seq at the
                -- moment the wait call itself starts and only satisfies on
                -- a STRICTLY GREATER value observed on a later poll tick --
                -- fixing the old latched behavior where a session that
                -- reported once satisfied every subsequent wait forever,
                -- even one issued well after a lead sent it a follow-up
                -- message and wanted to observe the NEXT report. 0 for
                -- every pre-v66 row (honest: no report ever bumped it).
                -- Surfaced as `reportSeq` on `orchestrator get`/`sessions`
                -- (AgentSessionJson.cpp) and on every per-session `wait`
                -- row (ToolsOrchestrator.cpp) so a caller can also pass an
                -- explicit `afterReportSeq` baseline it read earlier.
                report_seq               INTEGER NOT NULL DEFAULT 0,
        )sql"
        // Fourth adjacent-literal split: the v82
        // usage_* columns pushed this segment over MSVC's cap (C2026) again.
        // Mid-statement is fine -- the literals concatenate before anything
        // parses them.
        R"sql(
                -- v82: cumulative model usage from the
                -- child's own stream-json assistant lines (Storage/
                -- UsageIngest.hpp): distinct API calls, the four token
                -- counters, and the newest main-thread call's context size
                -- (input + cache tokens). All 0 for a harness that reports
                -- no usage, and for every pre-v82 row.
                usage_turns                 INTEGER NOT NULL DEFAULT 0,
                usage_input_tokens          INTEGER NOT NULL DEFAULT 0,
                usage_cache_creation_tokens INTEGER NOT NULL DEFAULT 0,
                usage_cache_read_tokens     INTEGER NOT NULL DEFAULT 0,
                usage_output_tokens         INTEGER NOT NULL DEFAULT 0,
                usage_context_tokens        INTEGER NOT NULL DEFAULT 0,
                -- v89: the context-
                -- rotation chain a session belongs to. All NULL for a session
                -- that never rotated (and for one whose rotated_to link has
                -- a missing end). lineage_id = the ROOT session's id, shared by
                -- every session of the chain; rotation_iteration = 1 for the
                -- root, +1 per successor (a 3-chain is 1, 2, 3; delete-splice
                -- does not renumber); rotated_from_session_id = the direct
                -- predecessor, UNIQUE (partial index below) so a predecessor
                -- has at most one successor; rotated_at_tokens = the
                -- predecessor's context size when the rotation fired. Not
                -- FKs on purpose: a lineage survives deletion of its root
                -- and delete_agent_session splices the chain itself. Written
                -- by AgentSessionStore::link_rotation; the rotated_to
                -- work_link and the title suffix stay as they were.
                lineage_id                  TEXT,
                rotation_iteration          INTEGER,
                rotated_from_session_id     TEXT,
                rotated_at_tokens           INTEGER,
                -- v90: the launch
                -- instruction binding, fixed for the session across process
                -- respawns/resumes (LaunchInstructions.hpp). 'replace' =
                -- context + endpoint base + role joined into one replacing
                -- --system-prompt (every pre-v90 row's behaviour); 'append' =
                -- endpoint base stays the base, context + role go in the
                -- additive channel. launch_context is the launch-time text
                -- prepended to the resolved instructions ('' = none).
                instruction_mode            TEXT NOT NULL DEFAULT 'replace' CHECK(instruction_mode IN ('replace', 'append')),
                launch_context              TEXT NOT NULL DEFAULT '',
                -- v93: what a Codex session
                -- runs with -- the approval policy and sandbox resolved at
                -- launch / respawn (CodexModels.hpp precedence) and the
                -- codex-cli version its app-server reported in the
                -- initialize reply (written later by the session's delivery
                -- worker). NULL for every Claude row and every pre-v93 row.
                codex_approval_policy       TEXT,
                codex_sandbox               TEXT,
                codex_cli_version           TEXT,
                -- v95: the device_token row whose
                -- phone launched this session (an Ask AI chat). NULL = not
                -- launched from a device, and for every pre-v95 row. Not an
                -- FK, same as the lineage columns; written and read by M2.
                launched_device_id          TEXT,
                -- v98 (role policy / execution variant): the
                -- IMMUTABLE launch binding (RolePolicyStore.hpp). NULL on a
                -- pre-v98 row, which resolves through legacy_role_alias.
                policy_id                   TEXT,
                policy_revision             INTEGER,
                variant_id                  TEXT,
                variant_revision            INTEGER,
                selected_by                 TEXT
                -- v103: scope_repo_id INTEGER is appended
                -- by kAgentSessionScopeRepoColumnDdl (the one string the
                -- fresh-create path and the v103 step share), not here.
            );

            CREATE INDEX agent_session_workspace_idx ON agent_session(workspace_id, updated_at);
            CREATE INDEX agent_session_external_idx ON agent_session(external_session_id);
            CREATE UNIQUE INDEX agent_session_rotated_from_uidx ON agent_session(rotated_from_session_id)
                WHERE rotated_from_session_id IS NOT NULL;
            CREATE INDEX agent_session_lineage_idx ON agent_session(lineage_id, rotation_iteration)
                WHERE lineage_id IS NOT NULL;
        )sql"
        // Third adjacent-literal split (see the
        // journal_entry boundary's own comment far above for why this is
        // safe and cost-free): the agent_profile/agent_session
        // enable_permission_prompts columns pushed the agent_permission_
        // request/endpoint segment back over MSVC's 65535-byte cap a
        // third time. Split here, the agent_session/agent_transcript_event
        // boundary — another arbitrary-but-stable seam, move it further
        // down if growth ever crosses the limit a fourth time.
        R"sql(
            -- Runner Core (v28) — one row per raw
            -- stdout chunk drained from a live Orchestrator::AgentProcess,
            -- keyed by the session id Orchestrator::AgentSessionRegistry
            -- hands out. Append-only, same shape discipline as journal/
            -- journal_entry above (no update, no delete — see
            -- TranscriptStore.hpp's own header comment). event_id is a
            -- plain INTEGER PRIMARY KEY (SQLite's own rowid alias), not a
            -- random hex id like journal_entry's — it doubles as the SSE
            -- route's resume cursor ("replay everything since N"), which a
            -- random id can't give without a second ordering column; rowid
            -- already IS that column, and is guaranteed strictly
            -- increasing here since this table never deletes a row.
            -- `body` is a BLOB, not TEXT: a spawned agent's raw stdout is
            -- arbitrary process output, not validated UTF-8 the way
            -- user-authored memory/journal text is — see
            -- Statement::bind_blob's own header comment for the same
            -- "genuinely binary data" reasoning. No *_fts table and no
            -- embedding rows for the same reason journal_entry has none:
            -- transcript content isn't the kind of thing digest/recall/
            -- search should ever surface.
            CREATE TABLE agent_transcript_event (
                event_id   INTEGER PRIMARY KEY,
                session_id TEXT NOT NULL,
                body       BLOB NOT NULL,
                created_at TEXT
            );

            CREATE INDEX agent_transcript_event_session_idx ON agent_transcript_event(session_id, event_id);

            -- v32 — the shared-DB bus the
            -- confirmed --permission-prompt-tool contract
            -- rides on: a nested per-session Kaarne MCP server
            -- (this table's WRITER, via its own permission_prompt tool
            -- call) and the dashboard kaarned (this table's READER/decider,
            -- via the API route the transcript's approve/deny block hits)
            -- are different PROCESSES that only share this sqlite file —
            -- no other IPC exists between them. `session_id` is the
            -- orchestrator session_id from ToolDeps::own_agent_session_id
            -- (KAARNE_AGENT_SESSION_ID, this doc's own earlier commit), NOT
            -- FK-constrained, same convention agent_transcript_event
            -- already uses for the same reason (the writer's own session
            -- row may not exist in THIS row's transaction's view yet).
            -- `tool_input` is the tool call's `input` object, stored as
            -- opaque JSON text — nothing here needs to query into it.
            -- `status` starts 'pending' and the writer POLLS this exact
            -- row until it stops being 'pending' (no timeout, matches
            -- the CLI's own indefinite wait); `message`
            -- is the deny reason when set by the dashboard's decision,
            -- always NULL for 'allow'. `updated_input` (v96) is
            -- the input a human edited before
            -- allowing (opaque JSON text, NULL for every unedited decision
            -- and always for 'deny'); the tool runs with it instead of
            -- tool_input and Claude is not told, so the pair is the audit.
            CREATE TABLE agent_permission_request (
                request_id    TEXT PRIMARY KEY,
                session_id    TEXT NOT NULL,
                tool_name     TEXT NOT NULL,
                tool_input    TEXT NOT NULL,
                tool_use_id   TEXT NOT NULL,
                status        TEXT NOT NULL DEFAULT 'pending' CHECK(status IN ('pending', 'allow', 'deny')),
                message       TEXT,
                created_at    TEXT,
                decided_at    TEXT,
                updated_input TEXT
            );

            CREATE INDEX agent_permission_request_session_idx ON agent_permission_request(session_id, created_at);
        )sql"
        // Second adjacent-literal split (see the journal_entry boundary's
        // own comment above for why this is safe and cost-free): v38's
        // endpoint/endpoint_preset block pushed the previous segment back
        // over MSVC's 65535-byte single-literal cap again. Split here,
        // the agent_permission_request/endpoint boundary — another
        // arbitrary-but-stable seam, move it further down if growth ever
        // crosses the limit a third time.
        R"sql(
            -- v29, superseded by v38 (then v39
            -- the Four Layers consensus) — `endpoint` is
            -- the second of the four layers (Endpoint / Credential /
            -- Harness / Runner). v38's `kind` forked on the wrong axis
            -- (anthropic_subscription vs anthropic_api is the SAME target
            -- with different auth; auth belongs to the harness's auth
            -- modes and the credential table, never the endpoint) --
            -- fixed here, days after v38 landed, before anything else
            -- calcified on it. An endpoint is now a pure named target:
            -- WHERE requests go, nothing else. NEVER a harness (the
            -- harness itself is an in-code registry, claude-code today --
            -- nothing here describes HOW to invoke a CLI or WHICH auth
            -- mode it runs under) and NEVER a credential (that moved out
            -- to its own table -- an endpoint
            -- carries no secret and no credential_ref at all anymore).
            -- Instance-level (no workspace_id -- a per-workspace catalog
            -- was premature;
            -- author_id keeps "who added this" attribution without
            -- workspace scoping). `can_agent`/`can_raw` are the
            -- capability flags from the Four Layers table: Agent = a
            -- harness can drive interactive sessions against this target;
            -- Raw = direct model access for embeddings/distill/compose.
            -- Both default true (capabilities exposed, never locked
            -- behind the backend) -- an
            -- admin narrows them explicitly if a target genuinely can't
            -- do one or the other. WHICH PROTOCOLS this endpoint speaks
            -- (anthropic-messages/openai-chat/ollama-native -- Ollama
            -- speaks all three) is a real list, not a column here -- see
            -- `endpoint_protocol` just below; a bare name+URL row with no
            -- protocol rows yet is a real, honestly-incomplete state
            -- (freshly created, not yet configured), not an error.
            -- `extra_env` is a JSON object for the long tail a harness's
            -- own recipe needs beyond base_url -- NULL until a recipe
            -- actually needs it. last_probe_* cache the connection-probe
            -- task's most recent result so the settings page can show
            -- live health without re-probing on every page load;
            -- last_probe_models is a JSON array (Ollama's own /api/tags
            -- listing), NULL before any probe has run.
            CREATE TABLE endpoint (
                endpoint_id         TEXT PRIMARY KEY,
                label               TEXT NOT NULL,
                base_url            TEXT,
                default_model       TEXT,
                -- v36: task 086817a's own follow-up -- an endpoint spawn
                -- pointed at this row's base_url passes this verbatim as
                -- --system-prompt, REPLACING the CLI's own default
                -- (Claude Code's own real system prompt, tuned for its own
                -- models) rather than appending to it. NULL/empty omits
                -- the flag entirely, leaving the harness's own default
                -- untouched -- this is opt-in per endpoint, never a global
                -- override, and only meaningful alongside a base_url
                -- override (see ClaudeHarness.hpp's own comment on why a
                -- small local model needs a MUCH shorter prompt than the
                -- one written for Claude's own agentic capabilities).
                system_prompt       TEXT,
                extra_env           TEXT,
                can_agent           INTEGER NOT NULL DEFAULT 1,
                can_raw             INTEGER NOT NULL DEFAULT 1,
                -- v43: an embedding-capable endpoint's vector width had no DB
                -- home, so resolve_embedding_config (Server.cpp) still
                -- fell back to KAARNE_EMBEDDING_DIMENSIONS from the
                -- environment even for a DB-resolved endpoint. NULL for
                -- every non-embedding endpoint (meaningless there) and for
                -- an embedding endpoint not yet configured with one --
                -- resolve_embedding_role_provider's own fallback to the
                -- env var stays intact for exactly that honest gap, never
                -- silently assumed.
                dimensions          INTEGER,
                allow_remote        INTEGER NOT NULL DEFAULT 0,
                last_probe_at       TEXT,
                last_probe_ok       INTEGER,
                last_probe_message  TEXT,
                last_probe_models   TEXT,
                -- v94: WHICH server software answers at base_url -- the axis
                -- a protocol list cannot express (Ollama and llama-server
                -- both speak openai-chat, but differ in /props vs /api/show,
                -- context discovery, model loading). ollama | llama_server |
                -- generic; generic is the honest default for any row nobody
                -- classified. context_tokens is the admin-configured context
                -- window (NULL = unknown/probe-derived); last_probe_detail
                -- is the connection probe's JSON (server version, per-model
                -- context/capabilities), NULL before any probe wrote it.
                server_kind         TEXT NOT NULL DEFAULT 'generic' CHECK(server_kind IN ('ollama', 'llama_server', 'generic')),
                context_tokens      INTEGER,
                last_probe_detail   TEXT,
                author_id           INTEGER REFERENCES principal(principal_id),
                created_at          TEXT,
                updated_at          TEXT
            );
        )sql"
        // Split point: the endpoint additions pushed
        // this segment over MSVC's raw-string-literal limit (C2026), same
        // pattern as every earlier split point above.
        R"sql(
            -- v39: the protocols an endpoint speaks, as a real list (a
            -- CHECK-enforced join table, not a JSON column -- structural
            -- admin-authored data gets a real table in this codebase,
            -- JSON columns stay reserved for cached external listings
            -- like last_probe_models above). Ollama speaks all three;
            -- anthropic_api speaks anthropic-messages only; an
            -- openai_gateway (e.g. OpenRouter) speaks openai-chat only --
            -- see the v39 migration's own comment for the exact mapping
            -- carried over from v38's retired `kind` column.
            CREATE TABLE endpoint_protocol (
                endpoint_id TEXT NOT NULL REFERENCES endpoint(endpoint_id) ON DELETE CASCADE,
                protocol    TEXT NOT NULL CHECK(protocol IN ('anthropic-messages', 'openai-chat', 'ollama-native', 'openai-responses')),
                PRIMARY KEY (endpoint_id, protocol)
            );

            -- v40:
            -- the Credential layer -- AS WHOM a session authenticates,
            -- split from the endpoint (WHERE) entirely. Supersedes v38's
            -- single credential_ref-per-endpoint column, which structurally
            -- couldn't say "your subscription, a teammate's API key, same
            -- endpoint" -- a real table, any number of rows per endpoint.
            -- `principal_id` NULL means an instance-wide credential (a
            -- shared team key anyone's default may select); set means a
            -- personal BYOK/subscription ref OR an admin-assigned grant
            -- scoped to that one principal. `storage_kind` is the custody
            -- split itself: 'server_held' (admin-assigned keys, ALWAYS --
            -- the secret lives in the server's own file-backed secret
            -- store, same per-machine JSON mechanism Providers/
            -- LocalSecretStore.hpp already uses for endpoints, now keyed
            -- by credential_id instead; never in this DB, never in
            -- --backup by default; `ref` stays empty here, the secret
            -- store IS the reference) or 'machine_local' (personal BYOK +
            -- subscriptions, ALWAYS -- typed refs, "env:<NAME>" or
            -- "file:<path>", resolved on whichever machine actually spawns
            -- the harness; the secret itself never transits, `ref` names
            -- WHERE to look). `server_runner_only` confines a server-held
            -- key to server-runner sessions -- for keys that must never
            -- reach a client runner's command channel.
            -- Resolving which credential a session actually uses (splitting
            -- by storage_kind, honest provenance display) is a later
            -- change's job, not this table's -- this is the custody
            -- split becoming real data, not yet consumed.
            CREATE TABLE credential (
                credential_id      TEXT PRIMARY KEY,
                endpoint_id        TEXT NOT NULL REFERENCES endpoint(endpoint_id) ON DELETE CASCADE,
                principal_id       INTEGER REFERENCES principal(principal_id),
                storage_kind       TEXT NOT NULL CHECK(storage_kind IN ('server_held', 'machine_local')),
                ref                TEXT,
                label              TEXT NOT NULL,
                server_runner_only INTEGER NOT NULL DEFAULT 0,
                -- v47:
                -- groups server_held rows into a named pool a principal
                -- gets auto-assigned into (see credential_assignment just
                -- below) rather than everyone hitting one shared key.
                -- NULL for every machine_local row (personal refs are
                -- never pooled -- pooling only makes sense for a key the
                -- server itself hands out) and for a standalone server_held
                -- row nobody's grouped into a pool yet.
                credential_pool_id TEXT,
                author_id          INTEGER REFERENCES principal(principal_id),
                created_at         TEXT,
                updated_at         TEXT
            );

            CREATE INDEX credential_endpoint_idx ON credential(endpoint_id);
            CREATE INDEX credential_principal_idx ON credential(principal_id);
            CREATE INDEX credential_pool_idx ON credential(credential_pool_id);

            -- v47: the sticky pool-member assignment a
            -- principal gets on their FIRST BYOK launch against an
            -- endpoint with a credential pool -- picked once (least-
            -- assigned pool member), then reused forever unless an admin
            -- reassigns it (CredentialAssignmentStore's own job, not this
            -- table's). One row per (principal, endpoint): a principal has
            -- exactly one standing assignment per endpoint, same
            -- reasoning principal_session_default's own PRIMARY KEY uses.
            -- ON DELETE CASCADE on all three FKs -- an assignment means
            -- nothing once any side of it is gone (a revoked credential's
            -- assignment un-assigns, doesn't dangle; resolution simply
            -- re-assigns from the remaining pool on next use).
            CREATE TABLE credential_assignment (
                principal_id  INTEGER NOT NULL REFERENCES principal(principal_id) ON DELETE CASCADE,
                endpoint_id   TEXT NOT NULL REFERENCES endpoint(endpoint_id) ON DELETE CASCADE,
                credential_id TEXT NOT NULL REFERENCES credential(credential_id) ON DELETE CASCADE,
                assigned_at   TEXT,
                PRIMARY KEY (principal_id, endpoint_id)
            );

            -- v47: the BYOK budget guardrail -- which
            -- models a principal may launch under BYOK auth against this
            -- endpoint. No row = unrestricted (the default; most
            -- principals never get one). `allowed_models` is a JSON array
            -- of model name strings -- a free-text list, not a CHECK enum,
            -- same reasoning endpoint.system_prompt and extra_env stay
            -- JSON/free-text: the real model catalog lives in each
            -- endpoint's own presets, not a schema-level vocabulary.
            -- Deliberately NEVER consulted for AmbientSubscription
            -- launches (doc's own ruling: restricting someone's own
            -- subscription login makes no sense) -- enforcement is
            -- ApiRoutes.cpp's job at launch time, this table only holds
            -- the policy.
            CREATE TABLE principal_endpoint_grant (
                principal_id    INTEGER NOT NULL REFERENCES principal(principal_id) ON DELETE CASCADE,
                endpoint_id     TEXT NOT NULL REFERENCES endpoint(endpoint_id) ON DELETE CASCADE,
                allowed_models  TEXT NOT NULL,
                author_id       INTEGER REFERENCES principal(principal_id),
                updated_at      TEXT,
                PRIMARY KEY (principal_id, endpoint_id)
            );

            -- v42 (layer 3 of the Four Layers table): "which model I like follows the person, not the
            -- workspace" — a principal's OWN session-launch default,
            -- genuinely cross-workspace (no workspace_id column at all,
            -- unlike role_default below). One row per principal
            -- (PRIMARY KEY = principal_id, upserted like role_default's
            -- own (workspace_id, role) convention); ON DELETE CASCADE
            -- with principal since an orphaned preference for a deleted
            -- principal means nothing. endpoint_id/credential_id are
            -- ON DELETE SET NULL, same "un-route rather than block or
            -- dangle" reasoning role_default's own endpoint_id uses --
            -- losing the endpoint a principal preferred shouldn't block
            -- deleting that endpoint, it should just fall the principal
            -- back to the instance default (role_default's own
            -- 'session_default' row) the resolution layer already reads
            -- for anyone with no personal row at all. Internal-role
            -- defaults (embeddings/distill/compose) are deliberately NOT
            -- here — those stay on role_default per layer 1, genuinely
            -- instance-level; only
            -- session-LAUNCH selection goes principal.
            CREATE TABLE principal_session_default (
                principal_id     INTEGER PRIMARY KEY REFERENCES principal(principal_id) ON DELETE CASCADE,
                endpoint_id      TEXT REFERENCES endpoint(endpoint_id) ON DELETE SET NULL,
                credential_id    TEXT REFERENCES credential(credential_id) ON DELETE SET NULL,
                model            TEXT,
                effort           TEXT,
                permission_mode  TEXT,
                updated_at       TEXT
            );

            -- v44 (layer 4 of the Four Layers table): the runner catalog -- ON WHICH MACHINE a session
            -- runs. Two kinds: exactly one 'server' row (the server
            -- process itself, seeded idempotently by ensure_server_runner
            -- -- "today's implicit 'local' convention, renamed honestly"
            -- per the plan's own out-of-scope note) carrying no token at
            -- all (the server never authenticates to itself over an
            -- outbound channel), and any number of 'client' rows (a
            -- registered machine, admin-minted via create_runner exactly
            -- like create_principal mints a principal's own bearer token
            -- -- "admin-approved" IS the act of minting one). The partial
            -- unique index below is the DB-level guarantee that a race
            -- between two ensure_server_runner calls can't ever produce a
            -- second server row. machine_fingerprint/last_seen_at start
            -- empty at registration time -- populated by whatever the
            -- outbound command channel's own heartbeat writes once plan
            -- 58's next task lands; this table only owns identity, never
            -- liveness tracking on its own. author_id is the ADMIN who
            -- minted a client row (nullopt for the seeded server row,
            -- which nobody "mints").
            CREATE TABLE runner (
                runner_id            TEXT PRIMARY KEY,
                label                TEXT NOT NULL,
                kind                 TEXT NOT NULL CHECK(kind IN ('server', 'client')),
                machine_fingerprint  TEXT,
                token_sha256         TEXT,
                author_id            INTEGER REFERENCES principal(principal_id),
                last_seen_at         TEXT,
                registered_at        TEXT,
                revoked_at           TEXT
            );
            CREATE UNIQUE INDEX runner_single_server_idx ON runner(kind) WHERE kind = 'server';
        )sql"
        // MSVC's raw-string-literal length limit (C2026 "string too big")
        // forces kSchemaDdl to be split into adjacent literals, same
        // pattern as every earlier split point above -- this one is new
        // as of v45, the `runner`/`runner_command` additions having
        // finally pushed the previous single trailing segment over the
        // limit.
        R"sql(
            -- v45: the outbound command channel's
            -- own durable queue -- "runner holds an outbound connection
            -- asking for work; server queues per-runner commands." Kept
            -- entirely separate from agent_session (no FK either way):
            -- the runner side of a launch/followup/interrupt/cancel is a
            -- DELIVERY concern (did this runner ever see this command),
            -- not a session-state concern -- same split IndexFile's own
            -- job queue keeps from the content it indexes. `payload` is a
            -- raw JSON blob, opaque to Storage (Storage stays JSON-free,
            -- same discipline as endpoint.extra_env) -- ApiRoutes.cpp
            -- shapes what a 'launch' vs 'followup' vs 'interrupt' vs
            -- 'cancel' payload actually contains. `delivered_at` NULL =
            -- still pending; claim_pending_commands sets it the moment a
            -- runner's poll picks a command up -- at-most-once delivery,
            -- no ack/redelivery protocol in this v1 (a runner that
            -- crashes mid-poll losing an already-claimed command is
            -- offline reconciliation's own job, not this
            -- table's). ON DELETE CASCADE with runner: a revoked-then-
            -- deleted runner's undelivered commands are meaningless the
            -- moment nothing can ever poll for them again (revoking alone
            -- does NOT delete the runner row, so this only fires if a
            -- runner row itself is ever hard-deleted, which no route
            -- does today -- forward-looking, not dead weight).
            -- v112: the table and its index
            -- live in kRunnerCommandDdl -- ONE string run by the
            -- fresh-create path (right after this DDL) and by the v112
            -- rebuild that widened the kind CHECK by 'model_apply' and
            -- 'model_stop'.

            -- The routing table, made data: which
            -- endpoint+model handles each auxiliary role (embeddings,
            -- summarization, wiki generation, commit-message drafting,
            -- memory distillation) plus a harness session's own defaults
            -- (`role` = 'session_default': endpoint/model/effort/
            -- permission_mode together). `role` deliberately carries no
            -- CHECK enum — the settings UI supplies the known role
            -- catalog, this table just stores whatever mapping was set
            -- for it. Stays workspace-scoped (unlike endpoint itself):
            -- which endpoint handles a role is a per-workspace routing
            -- decision even though the endpoint catalog it routes into is
            -- shared. endpoint_id is nullable (a role can be unassigned)
            -- and ON DELETE SET NULL so removing an endpoint un-routes a
            -- role instead of being blocked by it or silently orphaning a
            -- dangling reference.
            CREATE TABLE role_default (
                workspace_id     INTEGER NOT NULL REFERENCES workspace(workspace_id),
                role             TEXT NOT NULL,
                endpoint_id      TEXT REFERENCES endpoint(endpoint_id) ON DELETE SET NULL,
                model            TEXT,
                effort           TEXT,
                permission_mode  TEXT,
                author_id        INTEGER REFERENCES principal(principal_id),
                updated_at       TEXT,
                PRIMARY KEY (workspace_id, role)
            );

            -- Provider-level quick presets, re-pointed onto endpoint in
            -- v38: role_default's twin, one tier down — a NAMED
            -- model/effort/permission_mode combo scoped to one endpoint
            -- (e.g. "Opus - thorough" on the Anthropic subscription
            -- endpoint), so endpointPicker.js can offer a one-click fill
            -- instead of hand-setting three fields every launch. author_id
            -- answers the owner's own attribution concern ("who added
            -- Opus") natively, the reason a JSON column on `endpoint` was
            -- rejected. ON DELETE CASCADE (unlike role_default's SET
            -- NULL): a preset has no meaning independent of its endpoint,
            -- nothing to orphan-and-keep the way an unassigned role
            -- still does. UNIQUE(endpoint_id, label): "label unique per
            -- endpoint" per the task's own spec; empty-label refusal is
            -- a storage-layer check, not a CHECK constraint, matching
            -- create_endpoint's own empty-label validation style.
            CREATE TABLE endpoint_preset (
                preset_id        TEXT PRIMARY KEY,
                endpoint_id      TEXT NOT NULL REFERENCES endpoint(endpoint_id) ON DELETE CASCADE,
                label            TEXT NOT NULL,
                model            TEXT,
                effort           TEXT,
                permission_mode  TEXT,
                author_id        INTEGER REFERENCES principal(principal_id),
                created_at       TEXT,
                updated_at       TEXT,
                UNIQUE(endpoint_id, label)
            );

            CREATE INDEX endpoint_preset_endpoint_idx ON endpoint_preset(endpoint_id);

            -- The roster: orchestrator(
            -- action="launch")'s own role= capability boundary. Unlike
            -- role_default (one row per (workspace, role), upserted) this
            -- is real multi-row CRUD, same shape as endpoint_preset —
            -- UNIQUE(workspace_id, name) so `launch(role="verifier")`
            -- resolves unambiguously within a workspace, but different
            -- workspaces may each have their own "verifier". endpoint_id
            -- ON DELETE SET NULL (role_default's own convention, not
            -- endpoint_preset's CASCADE): a profile has real meaning
            -- independent of which endpoint it currently points at —
            -- losing that endpoint un-routes it back to ambient default,
            -- it doesn't delete the whole roster entry. allowed_tools is
            -- a JSON array of tool names, NULL = unrestricted; NOT
            -- enforced by launch() yet (no per-endpoint MCP tool-list
            -- filter exists in this codebase today — the same disclosed
            -- gap this plan's own "Side findings" section already names)
            -- — stored so the roster UI and a future enforcement pass
            -- have real data to work from, not invented on the day it's
            -- finally wired in.
            --
            -- can_delegate (v53, goal V3 "Going All In"): 0/1, DEFAULT 0
            -- so every pre-v53 profile keeps today's behavior unchanged.
            -- orchestrator(action="launch")'s own depth-refusal (Tools
            -- Orchestrator.cpp) unconditionally blocks a session that has
            -- an incoming spawned_by link — a launched session may never
            -- launch its own workers, capping delegation at depth 2. A
            -- session whose OWN resolved role (agent_session.role, looked
            -- up against this table by name — the same resolution
            -- Server::enforce_allowed_tools already does) has can_delegate
            -- = 1 is exempt from THAT refusal specifically — everything
            -- else (the 8-concurrent-children cap, every other launch
            -- rule) still applies unchanged. Lets a lead launch a
            -- coordinating "Overseer" that itself delegates, without
            -- opening depth up for every profile.
            -- can_notify_users (v54): 0/1, DEFAULT 0, same shape as can_delegate just above
            -- but gating session(action="notify") instead -- a spawned
            -- session raising a real "I'm waiting on you" rail
            -- notification about ITSELF. See AgentProfileStore.hpp and
            -- AgentNotificationStore.hpp for the full reasoning; only the
            -- roster's "Overseer" profile is meant to run with this on,
            -- seeded offline the same way can_delegate's own Overseer
            -- flip was (--edit-agent-profile, AdminCli.cpp) -- no
            -- schema-level profile seeding exists anywhere in this
            -- codebase.
            -- max_delegation_depth (v58): an integer 0-5, the per-profile ceiling on how
            -- many spawned_by hops a session launched under this profile
            -- may delegate before orchestrator(action="launch")/fanout/
            -- handoff refuse. 0 means "no delegation allowed" -- the
            -- owner's own words on the ruling. DEFAULT 0 so every
            -- pre-v58 profile keeps today's "cannot delegate" reading
            -- until an operator explicitly raises it via the Settings
            -- roster editor's new 0-5 select box. NOT enforced by this
            -- migration/column alone -- can_delegate above is still the
            -- column ToolsOrchestrator.cpp's depth-exemption check reads
            -- as of this task; switching that enforcement over to this
            -- column (and deciding whether can_delegate then becomes
            -- redundant) is the depth model's own scope, not this schema/roster-UI wiring task's.
            -- enable_permission_prompts (v63, a launch-time opt-in, default
            -- off, per profile, a human can override from the board): 0/1, DEFAULT 0, same shape as
            -- can_delegate/can_notify_users above. ToolsOrchestrator.cpp's
            -- own launch action resolves this from the CALLER-NAMED
            -- profile (falling back to false for a raw/no-role launch)
            -- and threads it into Orchestrator::build_claude_command_line
            -- exactly as ApiRoutes.cpp's own dashboard spawn route already
            -- does for its own `enablePermissionPrompts` body field --
            -- appends --permission-prompt-tool mcp__kaarne__permission_prompt
            -- so a real "ask" rule match surfaces a pending request on the
            -- dashboard instead of silently denying (lesson edc28a381,
            -- the bug this column exists to close). An explicit
            -- `enablePermissionPrompts` launch argument may override
            -- whatever the resolved profile says, in either direction.
        )sql"
        // MSVC's raw-string-literal length limit (C2026 "string too big"
        // -- see the mailbox boundary's own identical comment a bit further
        // down for the precedent) forces kSchemaDdl to be split into
        // adjacent literals -- this one is new as of v69,
        // 's can_build_
        // primary_checkout addition having finally pushed this segment
        // over the limit.
        R"sql(
            -- can_build_primary_checkout (v69): 0/1, DEFAULT 0 -- no name-based exception for any profile.
            -- ToolsBuild.cpp resolves this from the caller's own roster
            -- profile (agent_session.role by name, same lookup can_
            -- delegate/max_delegation_depth use) to exempt it from the
            -- primary-checkout refusal; see AgentProfileStore.hpp.
            --
            -- capability_flags (v73): INTEGER bitmask, DEFAULT 0
            -- for every profile, no exceptions baked in by name (same
            -- default-false-everywhere precedent can_build_primary_
            -- checkout's own comment documents). This is the FIRST
            -- capability modeled this way -- can_delegate/can_notify_
            -- users/can_build_primary_checkout above stay their own
            -- bespoke boolean columns (a migration folding them in is a
            -- separate, deliberately-deferred follow-up; see that task
            -- for why) -- but any NEW per-role capability from here on is
            -- meant to claim a bit here instead of a new column. See
            -- AgentProfileStore.hpp's AgentProfileCapability enum for the
            -- named bits (starts with kCapabilityReadAllTranscripts =
            -- 1 << 0) and ToolsOrchestrator.cpp's require_transcript_
            -- readable for the first consumer.
            CREATE TABLE agent_profile (
                profile_id             TEXT PRIMARY KEY,
                workspace_id           INTEGER NOT NULL REFERENCES workspace(workspace_id),
                name                   TEXT NOT NULL,
                role                   TEXT NOT NULL,
                endpoint_id            TEXT REFERENCES endpoint(endpoint_id) ON DELETE SET NULL,
                model                  TEXT,
                effort                 TEXT,
                permission_mode        TEXT,
                system_prompt_append   TEXT,
                allowed_tools          TEXT,
                can_delegate              INTEGER NOT NULL DEFAULT 0,
                can_notify_users          INTEGER NOT NULL DEFAULT 0,
                max_delegation_depth      INTEGER NOT NULL DEFAULT 0,
                enable_permission_prompts INTEGER NOT NULL DEFAULT 0,
                can_build_primary_checkout INTEGER NOT NULL DEFAULT 0,
                capability_flags         INTEGER NOT NULL DEFAULT 0,
                -- v84: see
                -- AgentProfileStore.hpp's AgentProfileRow::context_mode.
                context_mode              TEXT NOT NULL DEFAULT 'off' CHECK(context_mode IN ('off','rotate','compact')),
                context_threshold_tokens  INTEGER NOT NULL DEFAULT 300000,
                -- v88: the rule-set
                -- ref (e.g. 'worker-rules@v4') launch/handoff apply when no
                -- briefRef argument is given; NULL = none.
                default_brief_ref         TEXT,
                -- v90: the
                -- profile's default instruction mode for a launch that names
                -- none ('replace' = legacy; an explicit launch value wins).
                instruction_mode          TEXT NOT NULL DEFAULT 'replace' CHECK(instruction_mode IN ('replace', 'append')),
                -- v92: the harness
                -- this profile launches under ('claude_code' | 'codex'); NULL
                -- = inherit the instance default (kaarne_meta
                -- 'instance.default_harness', claude_code unless changed).
                harness                   TEXT,
                author_id                 INTEGER REFERENCES principal(principal_id),
                created_at             TEXT,
                updated_at             TEXT,
                UNIQUE(workspace_id, name)
            );

            CREATE INDEX agent_profile_workspace_idx ON agent_profile(workspace_id);

            -- agent_notification (v55): session(action="notify")'s one stored row kind --
            -- follows agent_watch's own "derived, not stored" exception
            -- precedent (see that table's comment): a human-facing "I'm
            -- waiting on you" ping has no live status column to derive
            -- from, so it needs a real row. `status` starts 'active'; a
            -- human dismissing it from the rail flips it to 'dismissed'.
            -- The OTHER clear path is deliberately NOT a column: read
            -- queries join agent_session and only surface a row whose
            -- session.status is still 'running' (ApiRoutes.cpp), so a
            -- session exiting clears its own notifications for free. See
            -- AgentNotificationStore.hpp for the full reasoning, incl. why
            -- this is NOT tied to needsInput.
            --
            -- `kind` (v74) -- distinguishes a system-raised notification
            -- (e.g. 'git_config_drift', Server::run_git_config_watch_pass)
            -- from the plain 'user' kind session(action="notify") itself
            -- raises. Added so a board-row consumer (AgentSessionJson.cpp)
            -- can pick out ONE specific system-raised kind by a real
            -- column instead of matching against `message` text -- see
            -- that file's own batch_git_config_drift_notifications comment.
            -- No CHECK enum here (unlike `status` above): new system kinds
            -- are expected to keep arriving without a migration each time,
            -- same "plain TEXT, no CHECK" precedent agent_session.harness/
            -- role already follow.
            CREATE TABLE agent_notification (
                notification_id TEXT PRIMARY KEY,
                workspace_id     INTEGER NOT NULL REFERENCES workspace(workspace_id),
                session_id       TEXT NOT NULL REFERENCES agent_session(session_id) ON DELETE CASCADE,
                message          TEXT NOT NULL,
                status           TEXT NOT NULL DEFAULT 'active' CHECK(status IN ('active','dismissed')),
                created_at       TEXT NOT NULL,
                dismissed_at     TEXT,
                author_id        INTEGER REFERENCES principal(principal_id),
                kind             TEXT NOT NULL DEFAULT 'user'
            );

            CREATE INDEX agent_notification_workspace_idx ON agent_notification(workspace_id, status, created_at);
            CREATE INDEX agent_notification_session_idx ON agent_notification(session_id, status);
        )sql"
        // Adjacent-literal split: keeps this segment under
        // MSVC's C2026 cap, same as the splits around agent_session.
        R"sql(
            -- usage_archive (v85): the
            -- usage of sessions already DELETED from the board, summed per
            -- work owner (the plan/task/question a session was spawned
            -- for). delete_agent_session folds the session's usage_*
            -- counters into the row of every owner linked to it by a
            -- 'spawned' work_link BEFORE the link and the session row go
            -- away, so `work get fields=["usage"]` still reads the cost of
            -- a finished task. One row per owner (not one per session): the
            -- rollup only ever needs the sum. No FK -- owners are three
            -- tables and a rollup of a vanished owner is just never read.
            CREATE TABLE usage_archive (
                owner_kind                  TEXT NOT NULL CHECK(owner_kind IN ('plan','task','question')),
                owner_id                    TEXT NOT NULL,
                sessions                    INTEGER NOT NULL DEFAULT 0,
                usage_turns                 INTEGER NOT NULL DEFAULT 0,
                usage_input_tokens          INTEGER NOT NULL DEFAULT 0,
                usage_cache_creation_tokens INTEGER NOT NULL DEFAULT 0,
                usage_cache_read_tokens     INTEGER NOT NULL DEFAULT 0,
                usage_output_tokens         INTEGER NOT NULL DEFAULT 0,
                PRIMARY KEY (owner_kind, owner_id)
            );

            -- mailbox (v65): one table, every queue name (a session_id
            -- for follow-ups, "broadcast:<workspace>" for broadcasts,
            -- etc. -- naming convention is an open question, not decided
            -- here). Ported directly from sqliteq/goqite's own schema.
            -- `id`/`created`
            -- default via SQLite expressions so a plain INSERT with just
            -- queue/body/priority/timeout already gets a correct row;
            -- Storage::Mailbox always supplies them explicitly instead
            -- (see Mailbox.cpp) so results are deterministic/testable
            -- rather than relying on SQLite's own randomblob()/strftime()
            -- defaults, but the defaults stay in the DDL as sqliteq's own
            -- documented shape and a safety net for any future direct
            -- INSERT. `received` is the redelivery counter AND the
            -- fencing token `mailbox_extend`/`mailbox_delete` guard
            -- against a stale/redelivered handle. `timeout` doubles as the delayed-send visibility
            -- time (`mailbox_send`'s `delay`) and the in-flight
            -- visibility deadline (`mailbox_receive`'s claim) -- both are
            -- "not visible again until this timestamp", so one column
            -- serves both meanings for free (goqite's own reasoning:
            -- ready and delayed are the same "timeout <= now" test).
            CREATE TABLE mailbox (
                id       TEXT    PRIMARY KEY DEFAULT ('m_' || lower(hex(randomblob(16)))),
                created  TEXT    NOT NULL DEFAULT (strftime('%Y-%m-%dT%H:%M:%fZ', 'now')),
                queue    TEXT    NOT NULL,
                body     TEXT    NOT NULL,
                timeout  TEXT    NOT NULL DEFAULT (strftime('%Y-%m-%dT%H:%M:%fZ', 'now')),
                received INTEGER NOT NULL DEFAULT 0,
                priority INTEGER NOT NULL DEFAULT 0,
                -- v81 -- a message-thread
                -- reply/origin row rides the SAME physical table as every
                -- other mailbox entry (goqite's own generic-queue shape),
                -- but is NEVER claimed via mailbox_receive/mailbox_extend/
                -- mailbox_delete: those are single-consumer visibility/
                -- fencing semantics for a work queue, the opposite of what
                -- a thread message needs (stay visible forever until a
                -- human explicitly resolves the thread). Thread rows use
                -- their own `queue` namespace ("thread:" || thread_id,
                -- MessageThreadStore.cpp), so FollowUpQueue's per-session
                -- queues and the "broadcast:<workspace>" queue never see
                -- them. NULL on every pre-existing/non-thread row (no CHECK
                -- enum on `direction` -- same "plain TEXT, validated by the
                -- Storage layer, not SQL" precedent agent_notification.kind
                -- already set, for the identical "ALTER-adding a CHECK
                -- against a live, non-empty STRICT table is needless
                -- migration risk" reason -- see MessageThreadStore.cpp).
                -- `priority` above is ALSO this thread message's
                -- priority field -- no new column needed, it's the exact
                -- same "how urgently should this be surfaced" concept
                -- FollowUpQueue already uses this column for.
                thread_id  TEXT,
                direction  TEXT, -- 'agent_to_user' | 'user_to_agent', thread rows only
                read_at    TEXT, -- NULL until read; only ever set on an agent_to_user row
                -- v95: who wrote a user_to_agent
                -- reply and from which phone. NULL for agent rows, for every
                -- non-thread row and for every row written before v95. Not
                -- FKs (ALTER-added on a live STRICT table); M2 writes and
                -- reads them.
                author_principal_id INTEGER,
                author_device_id    TEXT
            ) STRICT;

            CREATE INDEX mailbox_queue_priority_created_idx ON mailbox (queue, priority DESC, created);
            CREATE INDEX mailbox_thread_idx ON mailbox (thread_id, direction, read_at);

            -- message_thread (v81) -- the
            -- thread-level state that has no honest per-message home: a
            -- reply's own mailbox row (above) can't carry "is this WHOLE
            -- conversation open or resolved" or "which task did this start
            -- from" without denormalizing one fact onto every reply for no
            -- reader. `origin_session_id` is the agent session whose own
            -- `message(to="user", ...)` call started this thread --
            -- POST /api/agent-sessions/:id/messages's own `thread` reply
            -- path (ApiRoutes.cpp) requires a reply's :id to match this
            -- column, so a reply can never land on a thread some OTHER
            -- session started. `origin_task_id` is optional provenance
            -- (which task the agent was working when it sent the first
            -- message) -- NULL for a thread with no task behind it, same
            -- "honest NULL, no sentinel" convention build_profile_json/
            -- endpoint_id above already use. `workspace_id` mirrors
            -- agent_notification's own scoping -- GET /api/inbox filters by
            -- it via workspaces_for_principal, same as
            -- /api/workspaces/:slug/notifications. `state` DOES get a CHECK
            -- constraint here, unlike mailbox's new columns above: exactly
            -- two values, never expected to grow a third the way
            -- agent_notification.kind does, and this table is brand new
            -- (never a live non-empty ALTER target), so there is no
            -- migration-risk argument against it the way there is for
            -- mailbox's own ALTER-added columns.
            --
            -- v86 (threads outlive their sender): origin_session_id is ON DELETE SET NULL (was NOT
            -- NULL ... CASCADE), so deleting a session keeps its threads,
            -- and NULL means "the sender's session row is gone".
            -- sender_role/sender_title are the posting session's role and
            -- title, recorded when it posts an agent_to_user message
            -- (MessageThreadStore.cpp). They are read only when the
            -- session row is gone; a live session's own row always wins.
            CREATE TABLE message_thread (
                thread_id         TEXT PRIMARY KEY,
                workspace_id      INTEGER NOT NULL REFERENCES workspace(workspace_id),
                origin_session_id TEXT REFERENCES agent_session(session_id) ON DELETE SET NULL,
                origin_task_id    TEXT,
                state             TEXT NOT NULL DEFAULT 'open' CHECK(state IN ('open','resolved')),
                created_at        TEXT NOT NULL,
                last_activity_at  TEXT NOT NULL,
                sender_role       TEXT,
                sender_title      TEXT
            );

            CREATE INDEX message_thread_workspace_idx ON message_thread(workspace_id, state, last_activity_at);
            CREATE INDEX message_thread_origin_session_idx ON message_thread(origin_session_id);
        )sql"
        // MSVC's raw-string-literal length limit (C2026 "string too big")
        // forces kSchemaDdl to be split into adjacent literals, same
        // pattern as every earlier split point above -- this one is new
        // as of v56, the agent_session_touched_file addition having
        // finally pushed the previous trailing segment over the limit.
        R"sql(
            -- v56 --
            -- agent_session.files_touched's own dedup backing: which
            -- distinct file_path values a tool_use block has named for
            -- this session, ever. A plain counter column alone can't tell
            -- "editing the same file twice" from "touching a new file"
            -- without either a full rescan (the rejected alternative)
            -- or this — a real, persisted set an INSERT OR
            -- IGNORE can check for "was this genuinely new" (via
            -- SELECT changes()) at drain time. See TranscriptCounters.cpp
            -- for the write path; this table is never read back directly
            -- by any route today, only used to gate the files_touched
            -- increment.
            CREATE TABLE agent_session_touched_file (
                session_id TEXT NOT NULL REFERENCES agent_session(session_id) ON DELETE CASCADE,
                file_path  TEXT NOT NULL,
                PRIMARY KEY(session_id, file_path)
            );

            -- The structured end-of-run artifact
            -- orchestrator(action="report") writes and action="handoff"/
            -- the board read instead of the raw transcript. Append-only
            -- (same discipline as journal_entry/agent_transcript_event —
            -- a session may report more than once, e.g. an interim status
            -- then a final one; "the report" a reader wants is the most
            -- recent row for that session_id, not a single mutated slot).
            -- files_changed/open_questions are JSON arrays (Storage stays
            -- JSON-free, these are opaque TEXT here, shaped/validated by
            -- the tool layer) — empty means "not recorded," never an
            -- empty-array fabrication. ON DELETE CASCADE: a report has no
            -- meaning independent of the session it's about, same
            -- reasoning endpoint_preset's own ON DELETE CASCADE gives.
            CREATE TABLE session_report (
                report_id      TEXT PRIMARY KEY,
                session_id     TEXT NOT NULL REFERENCES agent_session(session_id) ON DELETE CASCADE,
                outcome        TEXT NOT NULL,
                summary        TEXT,
                files_changed  TEXT,
                tests_run      TEXT,
                open_questions TEXT,
                author_id      INTEGER REFERENCES principal(principal_id),
                created_at     TEXT,
                -- v68 — see SessionReportRow's
                -- own header comment (SessionReportStore.hpp) for the full
                -- reasoning: the mechanically-verified (or, on a downgrade,
                -- mechanically-REFUTED) evidence behind a Verifier's
                -- outcome="done" report. NULL for every report this gate
                -- doesn't apply to, and for every pre-v68 row.
                merged_tip     TEXT,
                gate_log       TEXT,
                -- v71 -- see SessionReportRow::reporter_session_id's
                -- own header comment (SessionReportStore.hpp): the session
                -- that actually CALLED orchestrator(action="report"),
                -- distinct from session_id (who the report is ABOUT). No
                -- REFERENCES/FK here (unlike session_id's own ON DELETE
                -- CASCADE): a worker session's row can be, and routinely
                -- is, deleted (orchestrator delete reaps its worktree) well
                -- after it filed a report that must survive that deletion.
                -- NULL for every report this doesn't apply to (a bare
                -- operator/admin call with no owning session) and for
                -- every pre-v71 row.
                reporter_session_id TEXT,
                -- v77 — a "filed a
                -- follow-up" claim now carries the actual work id(s), and
                -- an "evidence" claim carries actual path(s) proven to
                -- exist on disk AT REPORT TIME (daemon-side stat, never
                -- trusted from the caller). Same raw-JSON-array-STRING
                -- convention as files_changed/open_questions above
                -- (Storage stays JSON-free) — filed_task_ids is every id
                -- this report claims to have filed, each one already
                -- proven to resolve via resolve_work_id (WorkStore.hpp)
                -- before this row is ever written (ToolsOrchestrator.cpp's
                -- report handler, or POST /internal/session-reports on the
                -- proxied path — see those call sites' own comments); NULL
                -- for every report this doesn't apply to (nothing filed,
                -- or a pre-v77 row).
                filed_task_ids TEXT,
                -- Every path this report claims as evidence, each one
                -- already proven to std::filesystem::exist at the moment
                -- this row was written -- a stat proves existence AT THAT
                -- INSTANT only, not that the path stays valid forever
                -- after. NULL for every report this doesn't apply to.
                evidence_paths TEXT
            );

            CREATE INDEX session_report_session_idx ON session_report(session_id, created_at);

            -- session_process (v75, "Job Object as a TRACKER"): every process ever observed in a
            -- session's own Job Object tracker, recorded the first drain
            -- tick it's seen (SessionProcessStore.hpp has the full design).
            -- (pid, start_time) is the process identity: start_time is an
            -- OPAQUE per-platform identity token stored as an INTEGER,
            -- compared for EXACT equality before any kill, so a reused pid
            -- can never match. Windows: the raw creation FILETIME (100ns
            -- ticks since 1601 UTC). Linux: the /proc/PID/stat starttime
            -- (clock ticks since boot) paired with the boot id, folded
            -- into the one integer. A token is only ever compared with one
            -- written by the same platform on the same host, never across
            -- platforms, so no migration and no version bump.
            -- Insert-once. Deliberately NO
            -- foreign key to agent_session: a deleted session's orphans
            -- must stay attributable to it, not vanish with its row.
            CREATE TABLE session_process (
                session_id    TEXT NOT NULL,
                pid           INTEGER NOT NULL,
                start_time    INTEGER NOT NULL,
                parent_pid    INTEGER,
                image         TEXT,
                command_line  TEXT,
                first_seen_at TEXT NOT NULL,
                PRIMARY KEY (session_id, pid, start_time)
            );

            CREATE INDEX session_process_identity_idx ON session_process(pid, start_time);

            -- The lease `fanout` uses (auto-
            -- claimed per task) so two fanned-out workers never take the
            -- same task, and a lone agent can claim its own via
            -- orchestrator(action="claim") before starting work.
            -- task_id is the PRIMARY KEY (not a composite with session_id):
            -- exactly one active claim per task at a time is the whole
            -- point, enforced structurally, not just by convention. No
            -- dedicated `claimed` work_link relation exists alongside
            -- this -- unlike spawned_by/verifies/raised_by, a claim needs
            -- expiry, which work_link's own schema has nowhere to put
            -- without widening a table everything else already depends
            -- on; this table is the single source of truth, "who holds
            -- what" is a plain query against it, not a second synced copy.
            -- expires_at NULL = held until explicitly released.
            CREATE TABLE work_claim (
                task_id     TEXT PRIMARY KEY REFERENCES task(task_id) ON DELETE CASCADE,
                session_id  TEXT NOT NULL REFERENCES agent_session(session_id) ON DELETE CASCADE,
                claimed_at  TEXT NOT NULL,
                expires_at  TEXT,
                author_id   INTEGER REFERENCES principal(principal_id)
            );

            CREATE INDEX work_claim_session_idx ON work_claim(session_id);

            -- orchestrator(action="watch")'s
            -- one stored notification kind: a WATCHER
            -- session subscribes to a TARGET session reaching a
            -- condition (needs_input/exited/question). One-shot --
            -- status flips active -> fired and stays there; re-arming
            -- is a fresh watch call. Firing is evaluated lazily where
            -- the payoff already is (the digest/recall hook-injection
            -- path, for the agent-facing half; the notifications rail
            -- route, for the human-facing half) -- this table only
            -- records who's watching what, never a background poller.
            CREATE TABLE agent_watch (
                watch_id           TEXT PRIMARY KEY,
                workspace_id       INTEGER NOT NULL REFERENCES workspace(workspace_id),
                watcher_session_id TEXT NOT NULL REFERENCES agent_session(session_id) ON DELETE CASCADE,
                target_session_id  TEXT NOT NULL REFERENCES agent_session(session_id) ON DELETE CASCADE,
                on_condition       TEXT NOT NULL CHECK(on_condition IN ('needs_input','exited','question')),
                status             TEXT NOT NULL DEFAULT 'active' CHECK(status IN ('active','fired')),
                created_at         TEXT NOT NULL,
                fired_at           TEXT,
                author_id          INTEGER REFERENCES principal(principal_id)
            );

            CREATE INDEX agent_watch_watcher_idx ON agent_watch(watcher_session_id, status);
            CREATE INDEX agent_watch_target_idx ON agent_watch(target_session_id, status);
            CREATE INDEX agent_watch_workspace_fired_idx ON agent_watch(workspace_id, status, fired_at);
        )sql"
        // Fourth adjacent-literal split (see the journal_entry boundary's
        // own comment far above for why this is safe and cost-free, and
        // the third split's own comment just above it for the most recent
        // precedent) -- the tool_call addition lands here
        // as a fresh seam, deliberately, rather than growing the previous
        // trailing segment blind. Move it further down if growth ever
        // pushes this segment over the limit in turn.
        R"sql(
            -- v64 -- tool_call: a
            -- per-call audit row for "which tool, how long, did it fail"
            -- queries that today only exist via a bounded transcript
            -- re-parse (AgentSessionToolCall.cpp's own
            -- find_last_tool_call_span) -- this table is a DERIVED index
            -- over the same event stream, not a replacement for
            -- TranscriptStore's own raw replay. Two writes
            -- per call: an INSERT at tool_call_start (PreToolUse-
            -- equivalent) with completed_at/duration_ms both NULL --
            -- that NULL IS the "still running" signal, read directly by
            -- Storage::tool_call_in_flight -- then an UPDATE at
            -- tool_call_complete (PostToolUse-equivalent) once the call
            -- finishes. id is a plain INTEGER PRIMARY KEY (SQLite's own
            -- rowid alias), same convention as agent_transcript_event.
            -- event_id above -- minted via last_insert_rowid() in the
            -- same single-INSERT-then-follow-up-SELECT shape
            -- append_transcript_event already uses (TranscriptStore.cpp),
            -- not a random hex id the way most other tables here mint
            -- their own -- the first design proposed
            -- a "tc_" + randomblob text id; ToolCallStore.hpp's own header
            -- comment documents this deliberate deviation. parameters/
            -- result/error are opaque JSON TEXT (Storage stays JSON-
            -- free); exactly one of result/error is ever set, enforced by
            -- ToolCallStore.cpp, not a CHECK constraint. No purge/
            -- retention policy in this v1 -- insert-only, forever, per
            -- the open retention-window question ("insert-only forever, a fixed TTL purge job,
            -- or tied to session archival/reap?") -- a later call,
            -- not this one's.
            CREATE TABLE tool_call (
                id           INTEGER PRIMARY KEY,
                session_id   TEXT    NOT NULL,
                name         TEXT    NOT NULL,
                parameters   TEXT,
                result       TEXT,
                error        TEXT,
                started_at   TEXT    NOT NULL,
                completed_at TEXT,
                duration_ms  INTEGER,
                -- v70: the transcript stream's own tool_use block id
                -- (the same value a tool_result block references via its own
                -- tool_use_id field) -- lets the frontend join a tool_call
                -- row back to the exact NDJSON block it came from instead of
                -- guessing by nearest timestamp. NULL for every pre-v70 row
                -- and for any call whose ingest path didn't capture one --
                -- honest-degradation-over-guessing, same as completed_at's
                -- own NULL-means-in-flight design just above.
                tool_use_id  TEXT
            );

            CREATE INDEX tool_call_session_started_idx ON tool_call(session_id, started_at DESC);
            CREATE INDEX tool_call_name_idx ON tool_call(name);
        )sql"
        // Fifth adjacent-literal split, same MSVC raw-string-literal
        // length limit as every split point above -- the build_job
        // addition lands here as a fresh seam.
        R"sql(
            -- v67 -- build_job: one row
            -- per `build` tool invocation that actually spawns
            -- kaarne-build.bat/.sh (Worktree.cpp's own generated launcher --
            -- this table never re-derives the build recipe, only records
            -- what ran). `session_id`/`origin_kind`/`origin_id` are a
            -- point-in-time COPY taken at spawn (origin_kind/origin_id read
            -- off the session's own 'spawned' work_link, list_backlinks'
            -- own shape -- see AgentSessionOrigin's header comment,
            -- AgentSessionStore.hpp), not a live join -- a session/task
            -- deleted or re-parented later must never retroactively change
            -- what an already-finished job's own row says it ran for.
            -- `runner` follows the runner convention (today always
            -- 'local' -- BuildJobRunner is an interface from day one, see
            -- ToolsBuild.cpp's own header comment, so a future remote
            -- runner needs no schema change, only a new value here).
            -- `system`/`head_sha` are resolved once at spawn
            -- (kaarne::Build::resolve_build_profile/Orchestrator::
            -- resolve_commit against `working_dir`) so a later `git`
            -- operation in the same worktree can never retroactively
            -- change what this row says it built against -- this is what
            -- lets a Verifier cite an
            -- Implementer's own job by id when head_sha matches exactly.
            -- `targets_json`/`summary_json` are raw TEXT (Storage stays
            -- JSON-free -- every other *_json column in this schema
            -- already follows this). `verdict` is left NULL at insert
            -- deliberately -- parsing the summary line and deciding
            -- pass/fail is the gate's job, not this table's insert path.
            -- `attempt_of` (a job_id this one retries) is unused today (no
            -- retry mechanism exists yet) but the column exists now so a
            -- later task never needs a second schema bump just to add it.
            CREATE TABLE build_job (
                job_id       TEXT    PRIMARY KEY DEFAULT ('bj_' || lower(hex(randomblob(16)))),
                session_id   TEXT,
                origin_kind  TEXT,
                origin_id    TEXT,
                repo_id      INTEGER,
                working_dir  TEXT    NOT NULL,
                runner       TEXT    NOT NULL DEFAULT 'local',
                action       TEXT    NOT NULL,
                system       TEXT,
                targets_json TEXT,
                head_sha     TEXT,
                status       TEXT    NOT NULL DEFAULT 'queued'
                                 CHECK(status IN ('queued','running','succeeded','failed','cancelled','orphaned','orphaned-alive')),
                os_pid       INTEGER,
                image_path   TEXT,
                log_path     TEXT,
                queued_at    TEXT    NOT NULL DEFAULT (strftime('%Y-%m-%dT%H:%M:%fZ', 'now')),
                started_at   TEXT,
                finished_at  TEXT,
                exit_code    INTEGER,
                summary_json TEXT,
                verdict      TEXT,
                attempt_of   TEXT,
                -- v80 -- the four-file canary (see
                -- ToolsBuild.cpp's own canary_file_paths comment):
                -- `canary_baseline_json` is the {"files":[{path,existed,
                -- mtimeTicks,sha256}, ...]} snapshot recorded right before
                -- spawn (a TOP-LEVEL job only -- a gate rerun child never
                -- records one, same "" default); `canary_result` is
                -- "identical" or "MISMATCH <path>" recorded once the
                -- process exits, re-comparing against the baseline. Both
                -- default '' ("not recorded" -- a rerun child, or a row
                -- that never reached run_job_to_completion at all)
                -- rather than NULL, matching every other TEXT column on
                -- this table that already uses '' the same way
                -- (image_path/log_path).
                canary_baseline_json TEXT NOT NULL DEFAULT '',
                canary_result         TEXT NOT NULL DEFAULT ''
            ) STRICT;

            CREATE INDEX build_job_session_idx ON build_job(session_id, queued_at);
            CREATE INDEX build_job_status_idx ON build_job(status);

            -- v76 --
            -- gate_attestation: one row per GREEN full-suite gate a session
            -- itself ran against one exact commit. Written by exactly two
            -- paths (ToolsBuild.cpp): a top-level `build action=test|all`
            -- job that ended succeeded with a 0-failed doctest line
            -- (source='build_job', build_job_id set), and `build
            -- action=attest` for a manually-run gate log (source='manual').
            -- Read by the kaarne-guard-git hook (GET /internal/gate-
            -- attestations) before it lets a Verifier's `merge --ff-only`
            -- through, and by REPORT-GATE (ReportGate.cpp) before a
            -- Verifier's outcome="done" report stands -- one table, one
            -- verification path (Storage::check_gate_attestation). An
            -- attestation is by definition green: cases_failed is kept for
            -- the record but CHECKed to 0, so a red row can never exist.
            -- commit_sha is always the full lowercase 40-hex sha -- keyed
            -- to the EXACT commit, so a rebase (a new sha) invalidates it.
            -- v97: `scope` says
            -- WHAT was green -- 'full' (the whole doctest suite; every row
            -- written before v97, every `build action=test|all` job, every
            -- `build action=attest`) or 'web' (a green top-level `build
            -- action=webtest` job whose change against the primary tip was
            -- web-only, MergeAdmission.hpp classify_web_only). `base_sha` is
            -- that primary tip for a 'web' row (NULL for 'full'). The two
            -- columns sit LAST, in the same order the v97 ALTERs append them,
            -- so a fresh and a migrated database have one column layout.
            -- check_gate_attestation (the full-suite verdict) reads only
            -- 'full' rows: a web row can never satisfy it.
            -- v109: the table and
            -- its two indexes live in kGateAttestationDdl -- ONE string run
            -- by the fresh-create path (right after this DDL) and by the
            -- v109 rebuild that widened the scope CHECK by 'lane'.

            -- v79 -- agent_permission_denial: one row per Claude Code
            -- PermissionDenied hook fire, i.e. every tool call ITS OWN
            -- auto-mode classifier refused before it ever reached either
            -- of the two PreToolUse guard scripts or Kaarne's MCP layer.
            -- Written by exactly one path: POST /internal/permission-
            -- denials (ApiRoutes.cpp), called by the provisioned
            -- PermissionDenied command hook (packaging/hooks/kaarne-
            -- report-denial.sh). Same audit-trail-only posture as
            -- agent_session_guard_refusal's own POST route (that one logs
            -- to the lifecycle log + a task note instead of a table --
            -- this needs to be QUERYABLE per-session for the board badge/
            -- count/`orchestrator get`'s lastDenial, hence its own table).
            -- `tool_input` is stored as opaque JSON text, same convention
            -- as agent_permission_request.tool_input (nothing here queries
            -- into it). `session_id` is NOT FK-constrained -- same
            -- convention as agent_transcript_event/agent_permission_request
            -- (the writer's own session row may not exist in this row's
            -- transaction's view yet, and a session can be deleted while
            -- its own denial history is still worth keeping). `reason` is
            -- the classifier's own denial text when the hook could read
            -- one off the PermissionDenied event; NULL, not empty string,
            -- when it couldn't (an honest "we don't know why" versus a
            -- reason that was itself the empty string). `created_at` is
            -- always this daemon's own clock (datetime('now'), set by the
            -- INSERT, same as agent_permission_request.created_at) --
            -- deliberately NEVER the hook-supplied `timestamp` field in the
            -- POST body, which is a worker-process clock this daemon has
            -- no way to verify; the request body's own `timestamp` is
            -- accepted (required, for the payload shape the task asked
            -- for) but not trusted for ordering/storage.
            CREATE TABLE agent_permission_denial (
                denial_id  INTEGER PRIMARY KEY,
                session_id TEXT    NOT NULL,
                tool_name  TEXT    NOT NULL,
                tool_input TEXT    NOT NULL,
                reason     TEXT,
                created_at TEXT    NOT NULL DEFAULT (strftime('%Y-%m-%dT%H:%M:%fZ', 'now'))
            );

            CREATE INDEX agent_permission_denial_session_idx ON agent_permission_denial(session_id, denial_id);
        )sql"
        // Split point: device_token gets its own
        // segment, same MSVC raw-string-literal limit (C2026) as above.
        R"sql(
            -- v95 (a device per member) -- one row per paired
            -- phone. principal_id is the MEMBER the device belongs to: every
            -- request made with this token acts as that principal.
            -- paired_by_principal_id is the admin who created the pairing
            -- code; the two may differ. Only the SHA-256 of the raw token is
            -- stored (DeviceTokenStore.cpp). expires_at = created_at + 30
            -- days, fixed at pairing and never extended by use; last_used_at
            -- and last_remote_addr are written at most once a minute per
            -- device. Times are 'YYYY-MM-DD HH:MM:SS' UTC, the same format
            -- as principal.created_at. revoked_at NULL = active.
            CREATE TABLE device_token (
                device_id              TEXT PRIMARY KEY,
                principal_id           INTEGER NOT NULL REFERENCES principal(principal_id),
                paired_by_principal_id INTEGER NOT NULL REFERENCES principal(principal_id),
                label                  TEXT NOT NULL,
                token_sha256           TEXT NOT NULL UNIQUE,
                scope                  TEXT NOT NULL CHECK(scope IN ('mobile')),
                created_at             TEXT NOT NULL,
                expires_at             TEXT NOT NULL,
                last_used_at           TEXT,
                last_remote_addr       TEXT,
                revoked_at             TEXT
            );

            CREATE INDEX device_token_principal_idx ON device_token(principal_id);
        )sql";

        // v100 (workspace-wide threads +
        // per-member read state) -- one read watermark per (thread,
        // principal): this principal has read every agent_to_user message of
        // the thread whose mailbox.created <= read_through (same
        // '%Y-%m-%dT%H:%M:%fZ' text as mailbox.created). No row = nothing read
        // yet. A watermark, not a per-message row: both Inboxes mark a whole
        // thread and messages are appended in time order. mailbox.read_at
        // stays as the workspace-wide "first read by anyone" marker the
        // auto-resolve rule hangs on (MessageThreadStore.cpp). Both FKs
        // CASCADE: a watermark means nothing once its thread or principal is
        // gone, and PrincipalStore::delete_principal must keep working.
        // Shared by the fresh-create path (ensure_schema) and the v100 step,
        // so the two cannot drift; IF NOT EXISTS for the step's replay.
        constexpr std::string_view kMessageThreadReadDdl = R"sql(
            CREATE TABLE IF NOT EXISTS message_thread_read (
                thread_id    TEXT    NOT NULL REFERENCES message_thread(thread_id) ON DELETE CASCADE,
                principal_id INTEGER NOT NULL REFERENCES principal(principal_id) ON DELETE CASCADE,
                read_through TEXT    NOT NULL,
                PRIMARY KEY(thread_id, principal_id)
            );

            CREATE INDEX IF NOT EXISTS message_thread_read_principal_idx ON message_thread_read(principal_id);
        )sql";

        // ---- v101 ----
        // A goal IS a release: goal gains tag/release_note/
        // released_sha/frozen_at and the 'frozen' status between current and
        // reached. The stored words stay planned|current|frozen|reached|
        // dropped; the UI labels current "open" and reached
        // "released". One DDL string per table, shared by the fresh-create
        // path (ensure_schema) and the v101 step, so the two cannot drift.
        // goal / goal_stage / work_edit_history are REBUILT by the v101 step
        // (SQLite cannot ALTER a CHECK), so their DDL is a plain CREATE
        // TABLE: the step drops the old table first (see the step's own
        // comment for the foreign-key handling). The three new tables are
        // IF NOT EXISTS: the step only adds them, and a replay is a no-op.
        //
        // The milestone tier above plans — a GROUPING,
        // deliberately not a fourth work atom (no priority, no blocked, no
        // links in v1 — the tier test: it exists to group and rank, the way
        // a workspace groups repos). "current" is a statement about team
        // attention no plan status makes; "reached" is an event. Close
        // discipline lives in WorkStore: reached refused with open member
        // plans, dropped needs a note, reaching auto-writes a critical
        // decision. v101: 'frozen' = the release takes no new members
        // (frozen_at stamps it); tag is optional; released_sha is the
        // attested primary tip the release was cut at; release_note is
        // markdown, folded into the reached decision. All four nullable, kept
        // LAST (the v11 column-order lesson). plan.goal_id, task.goal_id,
        // goal_stage.goal_id and goal_gate.goal_id reference this table by
        // name and survive the v101 rebuild.
        constexpr std::string_view kGoalDdl = R"sql(
            CREATE TABLE goal (
                goal_id      TEXT PRIMARY KEY,
                workspace_id INTEGER NOT NULL REFERENCES workspace(workspace_id),
                title        TEXT NOT NULL,
                summary      TEXT,
                status       TEXT NOT NULL CHECK(status IN ('planned','current','frozen','reached','dropped')),
                ordinal      INTEGER,
                author_id    INTEGER REFERENCES principal(principal_id),
                created_at   TEXT,
                updated_at   TEXT,
                closed_at    TEXT,
                close_note   TEXT,
                tag          TEXT,
                release_note TEXT,
                released_sha TEXT,
                frozen_at    TEXT
            );

            -- v57: same full-SCAN finding as
            -- symbol_repo_idx, for goal's workspace scoping
            -- (Storage/WorkStore.cpp's workspace-scoped goal listing).
            CREATE INDEX goal_workspace_idx ON goal(workspace_id);
        )sql";

        // A goal's own internal phases/lanes, scoped to
        // ONE goal (goal_id NOT NULL). `ordinal` is nullable ON PURPOSE:
        // ordinal 1,2,3... reads as sequential phases, NULL/shared-ordinal
        // rows read as an unordered lane group, ONE mechanism instead of a
        // separate "track" column. plan.stage_id and task.stage_id are real
        // FK membership. v101 REPLACES the goal-shaped vocabulary
        // with the stage's own lifecycle: planned -> open -> passed (a
        // passed stage can be reopened with a note, which lands in
        // close_note); opened_at/passed_at stamp the two transitions. The
        // v101 step maps current -> open and reached -> passed and refuses
        // a 'dropped' row by name (nothing is silently coerced). The stage
        // gates (goal_gate rows with stage_id set) roll up into the release
        // gate on read — a CHECK here enforces none of that. New
        // columns kept LAST.
        constexpr std::string_view kGoalStageDdl = R"sql(
            CREATE TABLE goal_stage (
                stage_id   TEXT PRIMARY KEY,
                goal_id    TEXT NOT NULL REFERENCES goal(goal_id),
                title      TEXT NOT NULL,
                ordinal    INTEGER,
                status     TEXT NOT NULL CHECK(status IN ('planned','open','passed')),
                author_id  INTEGER REFERENCES principal(principal_id),
                created_at TEXT,
                updated_at TEXT,
                closed_at  TEXT,
                close_note TEXT,
                opened_at  TEXT,
                passed_at  TEXT
            );
        )sql";

        // Work entities are editable under a propose/accept model: ONE generic
        // per-FIELD edit trail across the work entity kinds, keyed on (entity_kind, entity_id, field_name).
        // old_value is the value the field held immediately BEFORE the edit
        // (NULL = it was empty/unset); edited_by follows WorkProvenance's
        // convention (nullable, NULL = the operator). reason (v33)
        // is a general column; since v83 a 'note' row
        // carries the note text in it. v101 widens entity_kind by 'goal' and
        // 'stage' so goal/stage status transitions leave the same trail
        // plans and tasks do.
        constexpr std::string_view kWorkEditHistoryDdl = R"sql(
            CREATE TABLE work_edit_history (
                history_id  TEXT PRIMARY KEY,
                entity_kind TEXT NOT NULL CHECK(entity_kind IN ('plan','task','question','goal','stage')),
                entity_id   TEXT NOT NULL,
                field_name  TEXT NOT NULL,
                old_value   TEXT,
                edited_by   INTEGER REFERENCES principal(principal_id),
                edited_at   TEXT,
                reason      TEXT
            );

            CREATE INDEX work_edit_history_entity_idx ON work_edit_history(entity_kind, entity_id, edited_at);
            -- v83: the notes log and the
            -- attestation stream are both one field_name's rows, paged
            -- newest-first by `work get`.
            CREATE INDEX work_edit_history_field_idx ON work_edit_history(entity_kind, entity_id, field_name, edited_at);
        )sql";

        // goal_gate: ONE table, two scopes — stage_id NULL = a release gate,
        // stage_id set = a gate of that stage (stage gates roll up into
        // the release gate; the roll-up row 'stage_passed' is SYNTHESIZED on
        // read, never stored). kind: members_done / questions_closed (both
        // scopes), tip_attested_full / tip_attested_web (release scope),
        // last_landed_attested (stage scope) are COMPUTED on read — their row
        // only carries title/ordinal; 'manual' is ticked by a human
        // (ticked_by/ticked_at/note). The scope-kind pairing is the store's
        // rule, not a CHECK. The UNIQUE partial expression index keeps
        // one computed row per kind per scope; manual gates are unbounded.
        // FKs carry NO ON DELETE action on purpose: a future rebuild of goal
        // or goal_stage (the v101 pattern) drops the parent table, and a
        // cascading child would lose its rows there. created_at uses the
        // work tables' datetime('now') text. STRICT, gate_attestation style.
        constexpr std::string_view kGoalGateDdl = R"sql(
            CREATE TABLE IF NOT EXISTS goal_gate (
                gate_id    TEXT    PRIMARY KEY DEFAULT ('gg_' || lower(hex(randomblob(16)))),
                goal_id    TEXT    NOT NULL REFERENCES goal(goal_id),
                stage_id   TEXT    REFERENCES goal_stage(stage_id),
                kind       TEXT    NOT NULL CHECK(kind IN ('members_done','questions_closed','tip_attested_full',
                                                           'tip_attested_web','last_landed_attested','manual')),
                title      TEXT    NOT NULL,
                ordinal    INTEGER,
                ticked_by  INTEGER REFERENCES principal(principal_id),
                ticked_at  TEXT,
                note       TEXT,
                created_at TEXT    NOT NULL DEFAULT (datetime('now'))
            ) STRICT;

            CREATE UNIQUE INDEX IF NOT EXISTS goal_gate_kind_idx ON goal_gate(goal_id, COALESCE(stage_id, ''), kind)
                WHERE kind <> 'manual';
        )sql";

        // review: one row per verdict (every verdict is kept; the read shows
        // the newest per reviewer). subject_kind/subject_id is
        // polymorphic (goal | stage | task), so no FK on subject_id.
        // reviewer_id is the principal who reviewed; session_id the agent
        // session it came through, if any; attestation_id links a Verifier's
        // gate attestation (the attestation is the agent review on a
        // task). STRICT.
        constexpr std::string_view kReviewDdl = R"sql(
            CREATE TABLE IF NOT EXISTS review (
                review_id      TEXT    PRIMARY KEY DEFAULT ('rv_' || lower(hex(randomblob(16)))),
                subject_kind   TEXT    NOT NULL CHECK(subject_kind IN ('goal','stage','task')),
                subject_id     TEXT    NOT NULL,
                reviewer_id    INTEGER NOT NULL REFERENCES principal(principal_id),
                session_id     TEXT,
                verdict        TEXT    NOT NULL CHECK(verdict IN ('approve','request_changes')),
                note           TEXT,
                attestation_id TEXT,
                created_at     TEXT    NOT NULL DEFAULT (datetime('now'))
            ) STRICT;

            CREATE INDEX IF NOT EXISTS review_subject_idx ON review(subject_kind, subject_id);
        )sql";

        // change: the thin record born at two EXISTING write sites — a
        // green attestation writes it 'gated' (head_sha, base_sha,
        // attestation_id, task), the Verifier's guarded ff-only merge flips
        // it 'landed' (merged_tip, landed_at). UNIQUE (head_sha, session_id)
        // makes the gated upsert idempotent. task_id/repo_id/branch/base_sha
        // are nullable: an attestation does not always know them. Times use
        // gate_attestation's '%Y-%m-%dT%H:%M:%fZ' text (the rows it is read
        // beside). STRICT.
        constexpr std::string_view kChangeDdl = R"sql(
            CREATE TABLE IF NOT EXISTS change (
                change_id      TEXT    PRIMARY KEY DEFAULT ('ch_' || lower(hex(randomblob(16)))),
                task_id        TEXT,
                session_id     TEXT    NOT NULL,
                repo_id        INTEGER,
                branch         TEXT,
                base_sha       TEXT,
                head_sha       TEXT    NOT NULL,
                attestation_id TEXT,
                merged_tip     TEXT,
                status         TEXT    NOT NULL CHECK(status IN ('gated','landed')),
                created_at     TEXT    NOT NULL DEFAULT (strftime('%Y-%m-%dT%H:%M:%fZ', 'now')),
                landed_at      TEXT,
                UNIQUE(head_sha, session_id)
            ) STRICT;

            CREATE INDEX IF NOT EXISTS change_task_idx ON change(task_id);
        )sql";

        // The v101 backfill (also run on a replay): every existing goal gets
        // its four computed release gates, every existing stage its three
        // computed stage gates. INSERT OR IGNORE against goal_gate_kind_idx,
        // so a row that already exists is kept as it is.
        constexpr std::string_view kGoalGateBackfillSql = R"sql(
            INSERT OR IGNORE INTO goal_gate (goal_id, stage_id, kind, title, ordinal)
            SELECT g.goal_id, NULL, k.kind, k.title, k.ordinal
            FROM goal g
            CROSS JOIN (SELECT 'members_done' AS kind, 'Every member done' AS title, 1 AS ordinal
                        UNION ALL SELECT 'questions_closed', 'No open questions', 2
                        UNION ALL SELECT 'tip_attested_full', 'Tip attested (full suite)', 3
                        UNION ALL SELECT 'tip_attested_web', 'Tip attested (web suite)', 4) k;

            INSERT OR IGNORE INTO goal_gate (goal_id, stage_id, kind, title, ordinal)
            SELECT s.goal_id, s.stage_id, k.kind, k.title, k.ordinal
            FROM goal_stage s
            CROSS JOIN (SELECT 'members_done' AS kind, 'Every member done' AS title, 1 AS ordinal
                        UNION ALL SELECT 'questions_closed', 'No open questions', 2
                        UNION ALL SELECT 'last_landed_attested', 'Last landed change attested', 3) k;
        )sql";

        // ---- v102 ----
        // Named, workspace-scoped channels shared by agents and team members,
        // plus per-thread human participants for the existing Inbox threads.
        // mailbox and message_thread are NOT altered. One DDL string per
        // table, shared by the fresh-create path (ensure_schema) and the v102
        // step so the two cannot drift; IF NOT EXISTS for the step's replay.
        // Times are '%Y-%m-%dT%H:%M:%fZ' text, the format of mailbox.created
        // and message_thread.*_at, which the read model compares them with.
        //
        // Principal references: every FK to principal is ON DELETE CASCADE
        // (membership-like rows) or ON DELETE SET NULL (provenance on a row
        // that outlives its author), so PrincipalStore::delete_principal keeps
        // working. member_ref / target_ref are polymorphic TEXT (a principal_id
        // or a session LINEAGE id) and cannot carry an FK, so a principal row
        // also fills a real principal_id column (CASCADE) that a CHECK ties to
        // the ref: without it a deleted principal's rows would dangle and a
        // later principal re-using the INTEGER PRIMARY KEY would inherit them.
        // Session refs carry no FK: sessions are deleted, a lineage outlives
        // its root row.

        // channel: name follows the workspace slug grammar (is_valid_slug,
        // WorkspaceStore.hpp) and is unique per workspace (referenced as
        // #name within it). workspace_id is a plain FK, like
        // message_thread.workspace_id: delete_workspace destroys no content,
        // so it refuses while channels exist. archived_at NULL = active.
        // channel_id 'chn_' + 32 hex ('ch_' is change_id's prefix).
        constexpr std::string_view kChannelDdl = R"sql(
            CREATE TABLE IF NOT EXISTS channel (
                channel_id              TEXT    PRIMARY KEY DEFAULT ('chn_' || lower(hex(randomblob(16)))),
                workspace_id            INTEGER NOT NULL REFERENCES workspace(workspace_id),
                name                    TEXT    NOT NULL CHECK(name GLOB '[a-z0-9]*' AND name NOT GLOB '*[^a-z0-9-]*'),
                topic                   TEXT,
                created_by_principal_id INTEGER REFERENCES principal(principal_id) ON DELETE SET NULL,
                created_at              TEXT    NOT NULL DEFAULT (strftime('%Y-%m-%dT%H:%M:%fZ', 'now')),
                archived_at             TEXT,
                UNIQUE(workspace_id, name)
            ) STRICT;
        )sql";

        // channel_member: a human (member_kind 'principal', member_ref =
        // principal_id as text) or an agent session (member_kind 'session',
        // member_ref = the LINEAGE id, so a rotation successor keeps the
        // membership and the cursor). The row doubles as the read cursor
        // (last_read_post_id, 0 = nothing read): no separate watermark table.
        constexpr std::string_view kChannelMemberDdl = R"sql(
            CREATE TABLE IF NOT EXISTS channel_member (
                channel_id        TEXT    NOT NULL REFERENCES channel(channel_id) ON DELETE CASCADE,
                member_kind       TEXT    NOT NULL CHECK(member_kind IN ('principal','session')),
                member_ref        TEXT    NOT NULL,
                principal_id      INTEGER REFERENCES principal(principal_id) ON DELETE CASCADE,
                notify            TEXT    NOT NULL DEFAULT 'mentions' CHECK(notify IN ('mentions','all')),
                last_read_post_id INTEGER NOT NULL DEFAULT 0,
                joined_at         TEXT    NOT NULL DEFAULT (strftime('%Y-%m-%dT%H:%M:%fZ', 'now')),
                PRIMARY KEY(channel_id, member_kind, member_ref),
                CHECK((member_kind = 'principal' AND principal_id IS NOT NULL AND member_ref = CAST(principal_id AS TEXT))
                      OR (member_kind = 'session' AND principal_id IS NULL))
            ) STRICT;

            CREATE INDEX IF NOT EXISTS channel_member_ref_idx ON channel_member(member_kind, member_ref);
            CREATE INDEX IF NOT EXISTS channel_member_principal_idx ON channel_member(principal_id);
        )sql";

        // channel_post: AUTOINCREMENT so a post id is never re-used (cursors
        // and mention rows point at it). Markdown body. author_* is the
        // posting-time snapshot (the v86 lesson: sessions get deleted), so
        // only author_principal_id is an FK (SET NULL). reply_to_post_id is a
        // plain INTEGER: a self-FK would make a channel's cascade delete scan
        // the table once per post; the store checks it names a post of the
        // same channel. Soft delete = deleted_at set, body cleared.
        constexpr std::string_view kChannelPostDdl = R"sql(
            CREATE TABLE IF NOT EXISTS channel_post (
                post_id             INTEGER PRIMARY KEY AUTOINCREMENT,
                channel_id          TEXT    NOT NULL REFERENCES channel(channel_id) ON DELETE CASCADE,
                author_kind         TEXT    NOT NULL CHECK(author_kind IN ('principal','session')),
                author_principal_id INTEGER REFERENCES principal(principal_id) ON DELETE SET NULL,
                author_session_id   TEXT,
                author_role         TEXT,
                author_title        TEXT,
                author_device_id    TEXT,
                body                TEXT    NOT NULL,
                reply_to_post_id    INTEGER,
                created_at          TEXT    NOT NULL DEFAULT (strftime('%Y-%m-%dT%H:%M:%fZ', 'now')),
                deleted_at          TEXT,
                CHECK(author_kind <> 'session' OR author_session_id IS NOT NULL)
            ) STRICT;

            CREATE INDEX IF NOT EXISTS channel_post_channel_idx ON channel_post(channel_id, post_id);
            CREATE INDEX IF NOT EXISTS channel_post_author_principal_idx ON channel_post(author_principal_id);
        )sql";

        // channel_mention: who a post mentions and what delivery did with it.
        // (target_kind, target_ref, post_id) answers "unread mentions for me"
        // from the index; target_principal_id mirrors channel_member's FK
        // column.
        constexpr std::string_view kChannelMentionDdl = R"sql(
            CREATE TABLE IF NOT EXISTS channel_mention (
                post_id             INTEGER NOT NULL REFERENCES channel_post(post_id) ON DELETE CASCADE,
                target_kind         TEXT    NOT NULL CHECK(target_kind IN ('principal','session')),
                target_ref          TEXT    NOT NULL,
                target_principal_id INTEGER REFERENCES principal(principal_id) ON DELETE CASCADE,
                delivery            TEXT    NOT NULL DEFAULT 'none' CHECK(delivery IN ('queued','no_live_session','none')),
                PRIMARY KEY(post_id, target_kind, target_ref),
                CHECK((target_kind = 'principal' AND target_principal_id IS NOT NULL AND target_ref = CAST(target_principal_id AS TEXT))
                      OR (target_kind = 'session' AND target_principal_id IS NULL))
            ) STRICT;

            CREATE INDEX IF NOT EXISTS channel_mention_target_idx ON channel_mention(target_kind, target_ref, post_id);
            CREATE INDEX IF NOT EXISTS channel_mention_principal_idx ON channel_mention(target_principal_id);
        )sql";

        // channel_attachment: bytes live in the content-addressed blob table.
        // blob_id is not an FK: blob is wiped wholesale (AdminCli), and
        // deleting a channel leaves its blobs, the same as today's images.
        constexpr std::string_view kChannelAttachmentDdl = R"sql(
            CREATE TABLE IF NOT EXISTS channel_attachment (
                attachment_id INTEGER PRIMARY KEY,
                post_id       INTEGER NOT NULL REFERENCES channel_post(post_id) ON DELETE CASCADE,
                blob_id       TEXT    NOT NULL,
                name          TEXT    NOT NULL,
                media_type    TEXT    NOT NULL,
                bytes         INTEGER NOT NULL CHECK(bytes >= 0)
            ) STRICT;

            CREATE INDEX IF NOT EXISTS channel_attachment_post_idx ON channel_attachment(post_id);
        )sql";

        // message_thread_participant: the
        // humans taking part in an Inbox thread. added_by records how they got
        // there: 'origin' (initial participants when the agent opened it),
        // 'reply' (they replied), 'mention' (an @mention invited them, by
        // added_by_principal_id), 'backfill' (the v102 migration). Both FKs
        // CASCADE (as message_thread_read's); added_by_principal_id is
        // provenance and goes NULL with its principal.
        constexpr std::string_view kMessageThreadParticipantDdl = R"sql(
            CREATE TABLE IF NOT EXISTS message_thread_participant (
                thread_id             TEXT    NOT NULL REFERENCES message_thread(thread_id) ON DELETE CASCADE,
                principal_id          INTEGER NOT NULL REFERENCES principal(principal_id) ON DELETE CASCADE,
                added_by              TEXT    NOT NULL CHECK(added_by IN ('origin','reply','mention','backfill')),
                added_by_principal_id INTEGER NULL REFERENCES principal(principal_id) ON DELETE SET NULL,
                added_at              TEXT    NOT NULL,
                PRIMARY KEY(thread_id, principal_id)
            ) STRICT;

            CREATE INDEX IF NOT EXISTS message_thread_participant_principal_idx ON message_thread_participant(principal_id);
        )sql";

        // The v102 participant backfill, run once, when the
        // step creates message_thread_participant. Replies first so 'reply'
        // wins where both apply: every principal with a user_to_agent mailbox
        // row in the thread (mailbox.author_principal_id, v95; rows before v95
        // carry none) becomes 'reply', added_at = their first reply; then every
        // non-revoked admin (principal.is_admin = 1 AND revoked_at IS NULL) of
        // the instance becomes 'backfill' on every thread, INSERT OR IGNORE.
        // The reply statement is driven from message_thread into
        // mailbox_thread_idx (thread_id, direction, ...), so it reads the
        // user_to_agent mailbox rows of every thread -- one pass over all of
        // them, not a lookup for a few threads; the cost is one-off, at this
        // step. The principal join drops an author id whose principal no
        // longer exists.
        constexpr std::string_view kThreadParticipantBackfillSql = R"sql(
            INSERT OR IGNORE INTO message_thread_participant (thread_id, principal_id, added_by, added_by_principal_id, added_at)
            SELECT t.thread_id, m.author_principal_id, 'reply', NULL, MIN(m.created)
            FROM message_thread t
            JOIN mailbox m ON m.thread_id = t.thread_id AND m.direction = 'user_to_agent'
            JOIN principal p ON p.principal_id = m.author_principal_id
            GROUP BY t.thread_id, m.author_principal_id;

            INSERT OR IGNORE INTO message_thread_participant (thread_id, principal_id, added_by, added_by_principal_id, added_at)
            SELECT t.thread_id, p.principal_id, 'backfill', NULL, strftime('%Y-%m-%dT%H:%M:%fZ', 'now')
            FROM message_thread t
            JOIN principal p ON p.is_admin = 1 AND p.revoked_at IS NULL;
        )sql";

        constexpr std::array<std::string_view, 6> kInboxChannelsDdl = {
            kChannelDdl, kChannelMemberDdl, kChannelPostDdl, kChannelMentionDdl, kChannelAttachmentDdl, kMessageThreadParticipantDdl};

        // ---- v103 ----
        // agent_session.scope_repo_id: the repo a launch was SCOPED to (the
        // launch body's explicit repoId inside the launch workspace) -- not
        // repo_id, which is where the session physically ran and may be the
        // first-local-repo fallback (scope != cwd).
        // NULL = workspace-only scope, and every row written before v103.
        // Not an FK on purpose (same as launched_device_id / the lineage
        // columns): a scope is a preference and must never block a repo
        // row's future removal; readers tolerate a dangling id (it reads as
        // workspace-only). This ONE string is executed by BOTH the fresh-
        // create path (ensure_schema, right after kSchemaDdl) and the v103
        // step, so the two can never drift: SQLite appends the identical
        // column text to the stored CREATE TABLE either way. Additive only,
        // never dropped (Kaarne has no down-steps).
        constexpr std::string_view kAgentSessionScopeRepoColumnDdl = "ALTER TABLE agent_session ADD COLUMN scope_repo_id INTEGER;";

        // ---- v104. A context rotation as a tracked attempt on the session row
        // (kaarne/Storage/AgentSessionStore.hpp RotationAttemptUpdate):
        //   rotation_state           NULL | requested | awaiting_report |
        //                            launching | failed | done
        //   rotation_attempts        attempts in the current round
        //   rotation_last_error      the last failed attempt's reason
        //   rotation_last_attempt_at when the last attempt began (UTC)
        //   rotation_next_attempt_at when the next automatic retry is due;
        //                            NULL on a failed row = gave up
        //   rotation_report_seq      the report_seq a launch consumed (a
        //                            handoff report at or below it is never
        //                            re-used, also across a daemon restart)
        // Additive only, no backfill (every existing row reads "never
        // attempted"). ONE array executed by BOTH the fresh-create path and
        // the v104 step (each ALTER pragma_table_info-guarded there), so the
        // two can never drift.
        // ---- v105 ----
        // goal_stage.body, nullable TEXT -- the stage's scope / wording
        // (markdown), edited from the Stages page and work(action="update").
        // NULL = no scope written, and every row written before v105 (no
        // backfill). kGoalStageDdl (the v101 rebuild's string) is NOT
        // changed: a pre-v101 database is rebuilt to the v101 shape and then
        // gets this column from the v105 step, so this ONE ALTER string,
        // executed by BOTH the fresh-create path and the step, keeps the two
        // stored DDLs identical. A future rebuild of goal_stage must carry
        // `body` over. Additive only, never dropped.
        constexpr std::string_view kGoalStageBodyColumnDdl = "ALTER TABLE goal_stage ADD COLUMN body TEXT;";

        // thread_attachment -- the files of an Inbox
        // thread row (a `mailbox` row, TEXT id), the same shape as
        // channel_attachment: bytes in the content-addressed blob table
        // (blob_id not an FK, same reason as channel_attachment), n = 0-based
        // position in the reply. ON DELETE CASCADE with its mailbox row
        // (discard_message_thread, a purge). Additive, no backfill (no thread
        // row has ever had a stored attachment). ONE STRICT IF NOT EXISTS DDL
        // shared by fresh-create and the step, so a replay is a no-op.
        constexpr std::string_view kThreadAttachmentDdl = R"sql(
            CREATE TABLE IF NOT EXISTS thread_attachment (
                mailbox_id TEXT    NOT NULL REFERENCES mailbox(id) ON DELETE CASCADE,
                n          INTEGER NOT NULL CHECK(n >= 0),
                blob_id    TEXT    NOT NULL,
                name       TEXT    NOT NULL,
                media_type TEXT    NOT NULL,
                bytes      INTEGER NOT NULL CHECK(bytes >= 0),
                PRIMARY KEY(mailbox_id, n)
            ) STRICT;
        )sql";

        // v109 -- the
        // gate_attestation table (kSchemaDdl's comment above its old spot
        // carries the v76/v97 reasoning) and its two indexes, ONE string
        // shared by the fresh-create path and the v109 rebuild, so a fresh
        // and a migrated database store the same table SQL. `scope` gains
        // 'lane': a light-tier job's green run, admitted only into a
        // kaarne/lane-* branch -- it
        // never satisfies the full-suite verdict, the case-count watermark
        // or a merge into main (every one of those reads filters
        // scope = 'full'). A 'lane' row's base_sha is the lane tip it was
        // gated against (GateAttestationStore enforces source build_job +
        // a 40-hex base_sha). Column order is the v97 order: scope and
        // base_sha LAST. Plain CREATE (no IF NOT EXISTS): the fresh path
        // runs it on an empty database, the v109 step right after its DROP.
        constexpr std::string_view kGateAttestationDdl = R"sql(
            CREATE TABLE gate_attestation (
                attestation_id TEXT    PRIMARY KEY DEFAULT ('ga_' || lower(hex(randomblob(16)))),
                session_id     TEXT    NOT NULL,
                commit_sha     TEXT    NOT NULL,
                source         TEXT    NOT NULL CHECK(source IN ('build_job','manual')),
                log_path       TEXT    NOT NULL,
                cases_total    INTEGER,
                cases_failed   INTEGER NOT NULL DEFAULT 0 CHECK(cases_failed = 0),
                repo_id        INTEGER,
                build_job_id   TEXT,
                created_at     TEXT    NOT NULL DEFAULT (strftime('%Y-%m-%dT%H:%M:%fZ', 'now')),
                scope          TEXT    NOT NULL DEFAULT 'full' CHECK(scope IN ('full','web','lane')),
                base_sha       TEXT
            ) STRICT;
            CREATE INDEX gate_attestation_commit_idx ON gate_attestation(commit_sha, session_id);
            CREATE INDEX gate_attestation_session_idx ON gate_attestation(session_id, created_at);
        )sql";

        // reap_run -- one row per reap run of the
        // dashboard's reap thread (Server::run_periodic_worktree_reap): written
        // 'running' when the run STARTS, completed with its counts when it ENDS
        // (Storage/ReapRunStore). The run log the Settings "Reaping" card reads
        // (GET /api/instance/reap-runs) and the source of the notifications
        // feed's derived 'reap' item. AUTOINCREMENT so an id is never reused
        // after a retention prune (the feed's fixed item id and the client
        // seen-maps key on it). A row left 'running' by a daemon that died is
        // closed 'interrupted' on the next boot. Additive, no backfill. ONE
        // STRICT IF NOT EXISTS DDL shared by fresh-create and the step.
        constexpr std::string_view kReapRunDdl = R"sql(
            CREATE TABLE IF NOT EXISTS reap_run (
                id                   INTEGER PRIMARY KEY AUTOINCREMENT,
                kind                 TEXT    NOT NULL,
                trigger              TEXT    NOT NULL CHECK(trigger IN ('scheduled', 'manual')),
                status               TEXT    NOT NULL CHECK(status IN ('running', 'ok', 'error', 'interrupted')),
                started_at           TEXT    NOT NULL,
                ended_at             TEXT,
                duration_ms          INTEGER CHECK(duration_ms IS NULL OR duration_ms >= 0),
                worktree_after_hours INTEGER NOT NULL,
                build_after_hours    INTEGER NOT NULL,
                interval_hours       REAL    NOT NULL,
                worktrees_reaped     INTEGER NOT NULL DEFAULT 0 CHECK(worktrees_reaped >= 0),
                worktrees_held       INTEGER NOT NULL DEFAULT 0 CHECK(worktrees_held >= 0),
                worktrees_young      INTEGER NOT NULL DEFAULT 0 CHECK(worktrees_young >= 0),
                build_dirs_reaped    INTEGER NOT NULL DEFAULT 0 CHECK(build_dirs_reaped >= 0),
                build_dirs_skipped   INTEGER NOT NULL DEFAULT 0 CHECK(build_dirs_skipped >= 0),
                scratch_dirs_reaped  INTEGER NOT NULL DEFAULT 0 CHECK(scratch_dirs_reaped >= 0),
                bytes_freed          INTEGER NOT NULL DEFAULT 0 CHECK(bytes_freed >= 0),
                errors               INTEGER NOT NULL DEFAULT 0 CHECK(errors >= 0),
                error_text           TEXT,
                dismissed_at         TEXT
            ) STRICT;
            CREATE INDEX IF NOT EXISTS reap_run_started_idx ON reap_run(started_at);
        )sql";

        struct AgentSessionRotationColumn
        {
            std::string_view name;
            std::string_view ddl;
        };
        constexpr std::array<AgentSessionRotationColumn, 6> kAgentSessionRotationAttemptColumns = {{
            {"rotation_state", "ALTER TABLE agent_session ADD COLUMN rotation_state TEXT;"},
            {"rotation_attempts", "ALTER TABLE agent_session ADD COLUMN rotation_attempts INTEGER NOT NULL DEFAULT 0;"},
            {"rotation_last_error", "ALTER TABLE agent_session ADD COLUMN rotation_last_error TEXT;"},
            {"rotation_last_attempt_at", "ALTER TABLE agent_session ADD COLUMN rotation_last_attempt_at TEXT;"},
            {"rotation_next_attempt_at", "ALTER TABLE agent_session ADD COLUMN rotation_next_attempt_at TEXT;"},
            {"rotation_report_seq", "ALTER TABLE agent_session ADD COLUMN rotation_report_seq INTEGER NOT NULL DEFAULT 0;"},
        }};

        // ---- v110 -- the agent host
        // a session runs under (kaarne-agent-host.exe owns the harness child;
        // the daemon is its client):
        //   host_pid           the host's OS pid
        //   host_start_time    the host's opaque Platform start token
        //                      (identity = (host_pid, host_start_time),
        //                      same rule as session_process)
        //   host_pipe          the local-pipe endpoint the host serves
        //   host_token         the per-session start token:
        //                      64 hex chars, never logged, never on a
        //                      command line, never in any other file
        //   host_acked_offset  the replay cursor: spool offset below
        //                      which every byte is persisted
        // All nullable: NULL host_pid = a stdio row (today's path).
        // Additive only, no backfill. ONE array executed by BOTH the
        // fresh-create path and the v110 step (each ALTER
        // pragma_table_info-guarded there), so the two can never drift.
        constexpr std::array<AgentSessionRotationColumn, 5> kAgentSessionHostColumns = {{
            {"host_pid", "ALTER TABLE agent_session ADD COLUMN host_pid INTEGER;"},
            {"host_start_time", "ALTER TABLE agent_session ADD COLUMN host_start_time INTEGER;"},
            {"host_pipe", "ALTER TABLE agent_session ADD COLUMN host_pipe TEXT;"},
            {"host_token", "ALTER TABLE agent_session ADD COLUMN host_token TEXT;"},
            {"host_acked_offset", "ALTER TABLE agent_session ADD COLUMN host_acked_offset INTEGER;"},
        }};

        // The per-case results of every test
        // job, written once at job end (Storage/TestCaseHistoryStore,
        // BuildProfile/TestCaseHistory) so an audit queries a table instead
        // of re-parsing gigabytes of job logs that are pruned after weeks:
        //   test_case_ingest  one row per ingested build job (job_id UNIQUE;
        //                     a re-ingest replaces it and, by CASCADE, its
        //                     rows) with the job's tip sha / action / scope /
        //                     verdict snapshot and the parsed counts;
        //   test_case_text    the interned phase / case-name / file strings
        //                     (a case name is ~100 bytes and repeats in every
        //                     run -- stored once);
        //   test_case_result  one row per case per job: ids, the line, the
        //                     outcome (0 pass, 1 fail, 2 incomplete = started
        //                     but never finished, 3 skip), the duration in
        //                     microseconds. WITHOUT ROWID on (ingest_id, seq):
        //                     ~20 bytes a row, the whole point at ~6k rows per
        //                     full gate;
        //   test_case_history the readable VIEW over the three (job_id,
        //                     head_sha, phase, name, file, line, status,
        //                     seconds, ...) -- what an audit selects from.
        // Retention (test_history_retention_days) deletes whole jobs by
        // ingested_at. Additive only, no backfill (old logs are not
        // re-parsed). ONE string run by BOTH the fresh-create path and the
        // v111 step; IF NOT EXISTS throughout, so a replay is a no-op.
        constexpr std::string_view kTestCaseHistoryDdl = R"sql(
            CREATE TABLE IF NOT EXISTS test_case_ingest (
                id           INTEGER PRIMARY KEY,
                job_id       TEXT    NOT NULL UNIQUE,
                attempt_of   TEXT,
                repo_id      INTEGER,
                head_sha     TEXT,
                action       TEXT    NOT NULL,
                scope        TEXT,
                verdict      TEXT,
                ingested_at  TEXT    NOT NULL,
                log_bytes    INTEGER NOT NULL DEFAULT 0 CHECK(log_bytes >= 0),
                cases        INTEGER NOT NULL DEFAULT 0 CHECK(cases >= 0),
                failed       INTEGER NOT NULL DEFAULT 0 CHECK(failed >= 0),
                incomplete   INTEGER NOT NULL DEFAULT 0 CHECK(incomplete >= 0),
                skipped      INTEGER NOT NULL DEFAULT 0 CHECK(skipped >= 0),
                truncated    INTEGER NOT NULL DEFAULT 0 CHECK(truncated IN (0, 1))
            ) STRICT;
            CREATE INDEX IF NOT EXISTS test_case_ingest_at_idx ON test_case_ingest(ingested_at);
            CREATE TABLE IF NOT EXISTS test_case_text (
                id    INTEGER PRIMARY KEY,
                text  TEXT    NOT NULL UNIQUE
            ) STRICT;
            CREATE TABLE IF NOT EXISTS test_case_result (
                ingest_id  INTEGER NOT NULL REFERENCES test_case_ingest(id) ON DELETE CASCADE,
                seq        INTEGER NOT NULL CHECK(seq >= 0),
                phase_id   INTEGER NOT NULL REFERENCES test_case_text(id),
                name_id    INTEGER NOT NULL REFERENCES test_case_text(id),
                file_id    INTEGER REFERENCES test_case_text(id),
                line       INTEGER CHECK(line IS NULL OR line > 0),
                outcome    INTEGER NOT NULL CHECK(outcome IN (0, 1, 2, 3)),
                micros     INTEGER CHECK(micros IS NULL OR micros >= 0),
                PRIMARY KEY (ingest_id, seq)
            ) STRICT, WITHOUT ROWID;
            CREATE VIEW IF NOT EXISTS test_case_history AS
                SELECT i.job_id AS job_id, i.attempt_of AS attempt_of, i.repo_id AS repo_id, i.head_sha AS head_sha,
                       i.action AS action, i.scope AS scope, i.verdict AS verdict, i.ingested_at AS ingested_at,
                       r.seq AS seq, p.text AS phase, n.text AS name, f.text AS file, r.line AS line,
                       CASE r.outcome WHEN 0 THEN 'pass' WHEN 1 THEN 'fail' WHEN 2 THEN 'incomplete' ELSE 'skip' END AS status,
                       r.micros / 1000000.0 AS seconds
                FROM test_case_result r
                JOIN test_case_ingest i ON i.id = r.ingest_id
                JOIN test_case_text p ON p.id = r.phase_id
                JOIN test_case_text n ON n.id = r.name_id
                LEFT JOIN test_case_text f ON f.id = r.file_id;
        )sql";

        // ---- v112 (the model host calls the server,
        // outbound only, admin-minted token) -- a Kaarne server tells a
        // registered model host which context to apply and sees its status.
        //   runner_command  the per-runner queue (v45), its kind CHECK widened
        //                   by 'model_apply' (desired state for one named
        //                   server of the host's model-host.json) and
        //                   'model_stop' (stop one named server). A column
        //                   CHECK: ALTER cannot widen it, so the step rebuilds
        //                   the table the v109 way from THIS string, which
        //                   the fresh-create path runs too (moved out of
        //                   kSchemaDdl). command_id (the rowid) is kept, so
        //                   FIFO order and claimed/unclaimed state survive.
        //                   Plain CREATE: the fresh path runs it on an empty
        //                   database, the v112 step right after its DROP.
        //                   Not STRICT, like its neighbours runner/endpoint.
        //                   The CHECK
        //                   widened again by 'model_pull', 'model_serve',
        //                   'store_set' -- same string,
        //                   same rebuild, guarded by 'store_set'.
        constexpr std::string_view kRunnerCommandDdl = R"sql(
            CREATE TABLE runner_command (
                command_id    INTEGER PRIMARY KEY,
                runner_id     TEXT NOT NULL REFERENCES runner(runner_id) ON DELETE CASCADE,
                kind          TEXT NOT NULL CHECK(kind IN ('launch', 'followup', 'interrupt', 'cancel', 'model_apply', 'model_stop', 'model_pull', 'model_serve', 'store_set')),
                payload       TEXT,
                created_at    TEXT,
                delivered_at  TEXT
            );
            CREATE INDEX runner_command_pending_idx ON runner_command(runner_id, delivered_at);
        )sql";

        //   runner.model_host            1 = this client runner is a model
        //                                host (kaarne model-host run): it may
        //                                receive model_* commands and report
        //                                status. A capability flag, not a
        //                                third runner.kind: a model host IS a
        //                                client runner (same token, queue and
        //                                heartbeat), and widening runner.kind
        //                                would mean rebuilding runner under
        //                                runner_command's FK.
        //   runner.model_host_status     the host's latest status report, raw
        //                                JSON (the shape of its
        //                                <KAARNE_HOME>/model-host-status.json);
        //                                NULL until the first report.
        //   runner.model_host_status_at  when that report arrived.
        //   endpoint.model_host_runner_id / model_host_server
        //                                the (model host, server name) an
        //                                endpoint is served by = "managed";
        //                                both NULL = unmanaged. ON DELETE SET
        //                                NULL: a hard-deleted host unlinks.
        // Additive, no backfill (no runner was a model host before v112). ONE
        // array per table executed by BOTH the fresh-create path and the v112
        // step (each ALTER pragma_table_info-guarded there).
        struct AddedColumn
        {
            std::string_view table;
            std::string_view name;
            std::string_view ddl;
        };
        constexpr std::array<AddedColumn, 5> kModelHostChannelColumns = {{
            {"runner", "model_host", "ALTER TABLE runner ADD COLUMN model_host INTEGER NOT NULL DEFAULT 0 CHECK(model_host IN (0, 1));"},
            {"runner", "model_host_status", "ALTER TABLE runner ADD COLUMN model_host_status TEXT;"},
            {"runner", "model_host_status_at", "ALTER TABLE runner ADD COLUMN model_host_status_at TEXT;"},
            {"endpoint", "model_host_runner_id",
                "ALTER TABLE endpoint ADD COLUMN model_host_runner_id TEXT REFERENCES runner(runner_id) ON DELETE SET NULL;"},
            {"endpoint", "model_host_server", "ALTER TABLE endpoint ADD COLUMN model_host_server TEXT;"},
        }};

        // ---- v113 -- launch briefs as
        // append-only DB revisions (Storage/BriefStore owns every statement):
        //   brief           one row per (workspace, name); `name` has the
        //                   brief-ref name grammar ([A-Za-z0-9][A-Za-z0-9_-]*).
        //   brief_revision  one row per (brief, revision N >= 1): the raw
        //                   bytes (BLOB -- CRLF/BOM kept byte-identical), the
        //                   lowercase hex sha256 OF those bytes, the author
        //                   (a principal id, NULL = the operator; no FK, the
        //                   role_policy_revision convention) and an optional
        //                   note. Never updated, never deleted: the store has
        //                   no such path, so `<name>@v<N>` is immutable.
        // Timestamps are bound from C++ (portable subset). Additive, no
        // backfill (`kaarne --import-briefs` is the one-shot import). ONE
        // string run by BOTH the fresh-create path and the v113 step; IF NOT
        // EXISTS throughout, so a replay is a no-op.
        constexpr std::string_view kBriefRevisionDdl = R"sql(
            CREATE TABLE IF NOT EXISTS brief (
                id            INTEGER PRIMARY KEY,
                workspace_id  INTEGER NOT NULL REFERENCES workspace(workspace_id),
                name          TEXT    NOT NULL CHECK(length(name) BETWEEN 1 AND 200),
                created_at    TEXT    NOT NULL,
                UNIQUE (workspace_id, name)
            ) STRICT;
            CREATE TABLE IF NOT EXISTS brief_revision (
                id          INTEGER PRIMARY KEY,
                brief_id    INTEGER NOT NULL REFERENCES brief(id),
                revision    INTEGER NOT NULL CHECK(revision >= 1),
                text        BLOB    NOT NULL,
                sha256      TEXT    NOT NULL CHECK(length(sha256) = 64),
                author_id   INTEGER,
                created_at  TEXT    NOT NULL,
                note        TEXT,
                UNIQUE (brief_id, revision)
            ) STRICT;
        )sql";

        // ---- v114 -- agent_session.
        // prompt_resolution, nullable TEXT: the JSON snapshot of what built a
        // session's instructions (policy revision, brief ref/revision/sha256,
        // the system-channel macro values, the system text's sha256). Storage
        // stores and returns the string verbatim; the JSON is built and read
        // in Mcp (the AgentProfileStore.hpp rule). NULL = a pre-v114 row (its
        // respawn re-derives the values live). Additive only, no backfill.
        // ONE string executed by BOTH the fresh-create path and the v114 step
        // (pragma_table_info-guarded there), so the two can never drift.
        constexpr std::string_view kAgentSessionPromptResolutionColumnDdl =
            "ALTER TABLE agent_session ADD COLUMN prompt_resolution TEXT;";

        // ---- v116 -- endpoint.runtime_json,
        // nullable TEXT: the model-host runtime recipe of a local endpoint
        // (the JSON object ModelHost::parse_runtime reads). Storage stores and
        // returns the string verbatim (the AgentProfileStore.hpp rule: JSON is
        // built and validated in Mcp). NULL = no recipe. Additive only, no
        // backfill. ONE string executed by BOTH the fresh-create path and the
        // v116 step (pragma_table_info-guarded there).
        constexpr std::string_view kEndpointRuntimeColumnDdl =
            "ALTER TABLE endpoint ADD COLUMN runtime_json TEXT;";

        // ---- v117 -- endpoint.label is
        // unique per instance, case-insensitive after trim: a UNIQUE index on
        // the normalised label (SQLite lower() folds ASCII only). ONE string run
        // by BOTH the fresh-create path and the v117 step; the step first
        // renames existing duplicates (dedupe_endpoint_labels) so the index can
        // be built. IF NOT EXISTS, so a replay is a no-op.
        constexpr std::string_view kEndpointLabelUniqueDdl =
            "CREATE UNIQUE INDEX IF NOT EXISTS endpoint_label_unique ON endpoint(lower(trim(label)));";

        // ---- v118 -- the policy capability mask
        // gains kPolicyCapLaunchMetered (1 << 11, RolePolicyStore.hpp) with NO
        // row change: every policy's bit stays 0 (v118 seeds nobody). The one
        // column: agent_session.metered_grant, nullable TEXT -- how a launch
        // onto a METERED endpoint (Storage::endpoint_is_metered) was granted,
        // "admin" (a principal / the operator launched it) or
        // "policy:<key>@<rev>" (the launching session's policy revision held
        // the bit); NULL = not metered, and every pre-v118 row. Written once at
        // birth by resolve_launch_binding's caller. Additive only, no backfill.
        // ONE string executed by BOTH the fresh-create path and the v118 step
        // (pragma_table_info-guarded there), so a replay is a no-op.
        constexpr std::string_view kAgentSessionMeteredGrantColumnDdl =
            "ALTER TABLE agent_session ADD COLUMN metered_grant TEXT;";

        // A sleeping session has no process and holds no cap slot, but keeps
        // its lineage, parent, children and worktree. slept_at is stamped when
        // the row goes 'sleeping'; sleep_requested_at is set by
        // orchestrator(action="sleep") and cleared when the daemon's next safe
        // point acts on it. Both nullable, no backfill. ONE array executed by
        // BOTH the fresh-create path and the v125 step (pragma_table_info-
        // guarded there), so a replay is a no-op.
        constexpr std::array<std::pair<std::string_view, std::string_view>, 2> kAgentSessionSleepColumns{{
            {"slept_at", "ALTER TABLE agent_session ADD COLUMN slept_at TEXT;"},
            {"sleep_requested_at", "ALTER TABLE agent_session ADD COLUMN sleep_requested_at TEXT;"},
        }};
        // A lead's run caps, 0 = off. ONE
        // array executed by BOTH the fresh-create path and the v126 step
        // (pragma_table_info-guarded there), so a replay is a no-op.
        constexpr std::array<std::pair<std::string_view, std::string_view>, 4> kAgentProfileRunCapColumns{{
            {"run_max_turns", "ALTER TABLE agent_profile ADD COLUMN run_max_turns INTEGER NOT NULL DEFAULT 40;"},
            {"run_max_minutes", "ALTER TABLE agent_profile ADD COLUMN run_max_minutes INTEGER NOT NULL DEFAULT 60;"},
            {"run_max_tokens_w", "ALTER TABLE agent_profile ADD COLUMN run_max_tokens_w INTEGER NOT NULL DEFAULT 0;"},
            {"idle_sleep_minutes", "ALTER TABLE agent_profile ADD COLUMN idle_sleep_minutes INTEGER NOT NULL DEFAULT 20;"},
        }};
        // The organisation a plan or a task
        // names, nullable INTEGER = org_chart.chart_id, NULL = inherit (task ->
        // plan -> the workspace default chart). No FK (the scope_repo_id
        // convention): Storage/WorkStore checks the chart is the workspace's own
        // before it writes. ONE array run by BOTH the fresh-create path and the
        // v129 step (pragma_table_info-guarded there), so a replay is a no-op.
        constexpr std::array<std::pair<std::string_view, std::string_view>, 2> kWorkOrgChartColumns{{
            {"plan", "ALTER TABLE plan ADD COLUMN org_chart_id INTEGER;"},
            {"task", "ALTER TABLE task ADD COLUMN org_chart_id INTEGER;"},
        }};
        // Which chart, revision and node a
        // session was launched under, and what the chart warned about in advise
        // mode (a JSON array of strings). Nullable, no FK (the scope_repo_id
        // convention), no backfill: a row launched with no chart stays NULL, and
        // a chart edit never rewrites a binding. ONE array + ONE index string run
        // by BOTH the fresh-create path and the v130 step (pragma_table_info-
        // guarded there), so a replay is a no-op.
        constexpr std::array<std::pair<std::string_view, std::string_view>, 4> kAgentSessionOrgColumns{{
            {"org_chart_id", "ALTER TABLE agent_session ADD COLUMN org_chart_id INTEGER;"},
            {"org_chart_revision", "ALTER TABLE agent_session ADD COLUMN org_chart_revision INTEGER;"},
            {"org_node", "ALTER TABLE agent_session ADD COLUMN org_node TEXT;"},
            {"org_chart_warnings", "ALTER TABLE agent_session ADD COLUMN org_chart_warnings TEXT;"},
        }};
        constexpr std::string_view kAgentSessionOrgNodeIndexDdl =
            "CREATE INDEX IF NOT EXISTS agent_session_org_node_idx ON agent_session(org_chart_id, org_node) WHERE org_node IS NOT NULL;";
        // agent_session.usage_* only ever
        // grows and has no day, so a per-day budget needs the growth per UTC day.
        // Storage/OrgChartStore (accrue_org_node_usage) is the only writer. No FK:
        // a deleted session's spend still counts for its day. ONE STRICT IF NOT
        // EXISTS DDL run by BOTH the fresh-create path and the v131 step.
        constexpr std::string_view kOrgNodeUsageDayDdl = R"sql(
            CREATE TABLE IF NOT EXISTS org_node_usage_day (
                session_id            TEXT    NOT NULL,
                day                   TEXT    NOT NULL,
                chart_id              INTEGER NOT NULL,
                node                  TEXT    NOT NULL,
                input_tokens          INTEGER NOT NULL DEFAULT 0,
                cache_creation_tokens INTEGER NOT NULL DEFAULT 0,
                cache_read_tokens     INTEGER NOT NULL DEFAULT 0,
                output_tokens         INTEGER NOT NULL DEFAULT 0,
                PRIMARY KEY (session_id, day)
            ) STRICT;
            CREATE INDEX IF NOT EXISTS org_node_usage_day_node_idx ON org_node_usage_day(chart_id, node, day);
        )sql";
        // v131: why the wake scheduler is holding an event back. NULL = it is not.
        // Set by mark_wake_events_refused, cleared when an attempt starts.
        constexpr std::array<std::pair<std::string_view, std::string_view>, 2> kWakeEventRefusalColumns{{
            {"refusal_reason", "ALTER TABLE wake_event ADD COLUMN refusal_reason TEXT;"},
            {"refusal_detail", "ALTER TABLE wake_event ADD COLUMN refusal_detail TEXT;"},
        }};
        // A question's tier (1..3, default 2 =
        // today's shipped tier), who set it (asker | rule | human) and the chart
        // node that rules it (NULL = the user). ONE array run by BOTH the
        // fresh-create path and the v132 step (pragma_table_info-guarded there),
        // so a replay is a no-op. No backfill: every existing question is tier 2
        // from its asker, ruled by the user, as before.
        constexpr std::array<std::pair<std::string_view, std::string_view>, 3> kQuestionTierColumns{{
            {"tier", "ALTER TABLE question ADD COLUMN tier INTEGER NOT NULL DEFAULT 2 CHECK(tier BETWEEN 1 AND 3);"},
            {"tier_source", "ALTER TABLE question ADD COLUMN tier_source TEXT NOT NULL DEFAULT 'asker' CHECK(tier_source IN ('asker','rule','human'));"},
            {"ruled_by_node", "ALTER TABLE question ADD COLUMN ruled_by_node TEXT;"},
        }};
        // v133: the rotation lineage a day row
        // counts for, because a per-session budget continues across a rotation and
        // the row outlives the session. NULL reads as the row's own session_id. The
        // ALTER is run by BOTH the fresh-create path and the v133 step
        // (pragma_table_info-guarded there); the backfill runs in the step only.
        constexpr std::string_view kOrgNodeUsageLineageColumnDdl = "ALTER TABLE org_node_usage_day ADD COLUMN lineage_id TEXT;";
        constexpr std::string_view kOrgNodeUsageLineageBackfill =
            "UPDATE org_node_usage_day SET lineage_id = (SELECT COALESCE(s.lineage_id, s.session_id) FROM agent_session s "
            "WHERE s.session_id = org_node_usage_day.session_id) WHERE lineage_id IS NULL;";
        // task.status gains 'deferred'. Same
        // in-place edit of the stored table SQL as v125 (a rebuild would DROP a table
        // other tables reference); Postgres: kTaskStatusWidenPgDdl (Schema.hpp).
        constexpr std::string_view kTaskStatusCheckBefore = "CHECK(status IN ('pending','in_progress','blocked','done','cancelled'))";
        constexpr std::string_view kTaskStatusCheckAfter =
            "CHECK(status IN ('pending','in_progress','blocked','done','cancelled','deferred'))";
        // v135: a note row may
        // carry its kind (landing|ruling|blocked|handoff|status) and a one-line
        // headline its author wrote. Nullable, no CHECK (Storage/WorkStore is the
        // only writer and owns the vocabulary), no backfill: an existing note stays
        // untyped. ONE array run by BOTH the fresh-create path and the v135 step
        // (pragma_table_info-guarded there), so a replay is a no-op.
        constexpr std::array<std::pair<std::string_view, std::string_view>, 2> kWorkEditHistoryNoteTypeColumns{{
            {"note_kind", "ALTER TABLE work_edit_history ADD COLUMN note_kind TEXT;"},
            {"note_title", "ALTER TABLE work_edit_history ADD COLUMN note_title TEXT;"},
        }};
        // v136: the engineering flow's
        // step on a change row (NULL = the engine never touched it), when it last
        // moved, the open exception / "would advance" key the engine woke someone
        // for (its dedupe), and the lane tip it sent "OK to merge" for (the
        // at-most-once guard per sha, written before the send). ONE array run by
        // BOTH the fresh-create path and the v136 step (pragma_table_info-guarded
        // there), so a replay is a no-op. No backfill.
        constexpr std::array<std::pair<std::string_view, std::string_view>, 4> kChangeFlowColumns{{
            {"flow_step", "ALTER TABLE change ADD COLUMN flow_step TEXT CHECK(flow_step IS NULL OR flow_step IN "
                          "('implement','verify','lane_merge','sweep','merge','landed'));"},
            {"flow_step_at", "ALTER TABLE change ADD COLUMN flow_step_at TEXT;"},
            {"flow_exception", "ALTER TABLE change ADD COLUMN flow_exception TEXT;"},
            {"flow_ok_sent_sha", "ALTER TABLE change ADD COLUMN flow_ok_sent_sha TEXT;"},
        }};
        // The question_attachment step.
        // Its rung is THIS constant and nothing else in this file:
        // renumbering the step is this one line (plus kSchemaVersion in Schema.hpp).
        constexpr int kQuestionAttachmentStep = 137;
        // The images of a question (slot 'question'), of its ruling ('ruling') and
        // of each proposal ('proposal', proposal_id set; '' for the other two) --
        // the third sibling of channel_attachment and thread_attachment: bytes in
        // the content-addressed blob table (blob_id not an FK, same reason as
        // theirs), n = the file's stable number within its slot (Storage/
        // QuestionAttachmentStore: a removed row leaves a gap, never a renumber).
        // proposal_id is not an FK either: it is '' for two of the three slots, and
        // a proposal is never deleted. That pairing (set exactly when slot =
        // 'proposal') is the store's rule, not a table CHECK: the table is
        // as designed, and Storage/QuestionAttachmentStore is its
        // only writer. Rows go with their question (ON DELETE
        // CASCADE; no delete path for a question exists today) -- so a future
        // rebuild of `question` must edit it in place like v125/v134, never DROP
        // it. added_by is provenance and goes NULL with its principal. Additive,
        // no backfill. ONE STRICT IF NOT EXISTS DDL run by BOTH the fresh-create
        // path and the step, so the two store the same table SQL and a replay is
        // a no-op.
        constexpr std::string_view kQuestionAttachmentDdl = R"sql(
            CREATE TABLE IF NOT EXISTS question_attachment (
                question_id TEXT    NOT NULL REFERENCES question(question_id) ON DELETE CASCADE,
                slot        TEXT    NOT NULL CHECK(slot IN ('question','ruling','proposal')),
                proposal_id TEXT    NOT NULL DEFAULT '',
                n           INTEGER NOT NULL CHECK(n >= 0),
                blob_id     TEXT    NOT NULL,
                name        TEXT    NOT NULL,
                media_type  TEXT    NOT NULL,
                bytes       INTEGER NOT NULL CHECK(bytes >= 0),
                added_by    INTEGER NULL REFERENCES principal(principal_id) ON DELETE SET NULL,
                added_at    TEXT    NOT NULL,
                PRIMARY KEY(question_id, slot, proposal_id, n)
            ) STRICT;
        )sql";
        // The task_pin step
        // (pins are kept per user on the server).
        // Its rung is THIS constant and nothing else in this file: renumbering
        // the step at merge is this one line (plus kSchemaVersion in Schema.hpp).
        constexpr int kTaskPinStep = 138;
        // A principal's pinned tasks -- the rail's "Pinned tasks" list. One row
        // per (principal, task); pinned_at is the FIRST pin (a re-pin keeps it)
        // and orders the list newest first. Storage/TaskPinStore is the only
        // writer and holds the 200-pins-per-principal ceiling (a store rule, not
        // a table CHECK). Both keys CASCADE: a pin goes with its principal and
        // with its task -- so a future rebuild of `task` must edit it in place
        // like v134, never DROP it. Additive, no backfill. ONE STRICT IF NOT
        // EXISTS DDL run by BOTH the fresh-create path and the step, so the two
        // store the same table SQL and a replay is a no-op.
        constexpr std::string_view kTaskPinDdl = R"sql(
            CREATE TABLE IF NOT EXISTS task_pin (
                principal_id INTEGER NOT NULL REFERENCES principal(principal_id) ON DELETE CASCADE,
                task_id      TEXT    NOT NULL REFERENCES task(task_id) ON DELETE CASCADE,
                pinned_at    TEXT    NOT NULL,
                PRIMARY KEY(principal_id, task_id)
            ) STRICT;
        )sql";
        // The org-bound step: who put a running
        // session on its chart node after its launch and when. org_bound_by is "principal:<id>" or "operator",
        // org_bound_at UTC "YYYY-MM-DD HH:MM:SS"; NULL = bound at launch, or not bound. Storage/AgentSessionStore
        // writes them (bind_agent_session_org_node; a rotation successor's INSERT copies its predecessor's).
        // Additive, nullable, no FK, no backfill -- the v130 / v118 shape. ONE array run by BOTH the fresh-create
        // path and the step (pragma_table_info-guarded there), so a replay is a no-op. Its rung is THIS constant
        // and nothing else in this file (plus kSchemaVersion in Schema.hpp).
        constexpr int kOrgBoundStep = 139;
        constexpr std::array<std::pair<std::string_view, std::string_view>, 2> kAgentSessionOrgBoundColumns{{
            {"org_bound_by", "ALTER TABLE agent_session ADD COLUMN org_bound_by TEXT;"},
            {"org_bound_at", "ALTER TABLE agent_session ADD COLUMN org_bound_at TEXT;"},
        }};
        // The repo-names step.
        // repo.root_path stays what it has always been -- the seed of every symbol id and entity id
        // (IndexFile.cpp, EntityResolve.cpp) -- and is never rewritten again; the name a repo is SHOWN and
        // ACCEPTED under becomes workspace.slug + "/" + repo.repo_key, read live (Storage::resolve_repo_name,
        // WorkspaceStore). repo_key is nullable: a row index_file creates lazily carries root_path only, and
        // its key reads as derived_repo_key(root_path) until create_repo / assign_repo fill it. Backfilled by
        // backfill_repo_keys below (key = the second half of a canonical "ws/key" root_path, else root_path;
        // a (workspace_id, key) clash is won by the repo already named slug/key, the other falls back to
        // root_path, then root_path + "~<repo_id>"; only NULL keys
        // are written, so a replay changes nothing). UNIQUE(workspace_id, repo_key): two repos of one
        // workspace never share a live name (NULL workspace_id / NULL key rows are distinct, on both
        // backends). rename_map: one row per rename a job (or a direct operator statement) made -- the old
        // value, the new value and the id it pointed at -- so an old name keeps resolving with a
        // "now called X" line; kinds workspace_slug, repo_name, local_root_prefix, repo_path_prefix,
        // symbol_id (the last three are written and read by later steps, not by this step). No FKs:
        // a map row outlives the workspace or repo it names (delete_workspace must never be blocked by it),
        // and job_id names a job table that does not exist yet. Append-only by convention (no
        // UPDATE/DELETE path in Storage). Additive, no down-step. ONE ALTER array + ONE index string + ONE
        // STRICT IF NOT EXISTS DDL run by BOTH the fresh-create path and the step (pragma_table_info-guarded
        // there), so the two store the same SQL and a replay is a no-op. Its rung is THIS constant and nothing
        // else in this file (plus kSchemaVersion in Schema.hpp).
        constexpr int kRepoNamesStep = 140;
        constexpr std::array<std::pair<std::string_view, std::string_view>, 1> kRepoKeyColumns{{
            {"repo_key", "ALTER TABLE repo ADD COLUMN repo_key TEXT;"},
        }};
        constexpr std::string_view kRepoKeyUniqueDdl =
            "CREATE UNIQUE INDEX IF NOT EXISTS repo_workspace_key_uidx ON repo(workspace_id, repo_key);";
        constexpr std::string_view kRenameMapDdl = R"sql(
            CREATE TABLE IF NOT EXISTS rename_map (
                rename_id    INTEGER PRIMARY KEY,
                kind         TEXT    NOT NULL CHECK(kind IN ('workspace_slug','repo_name','local_root_prefix','repo_path_prefix','symbol_id')),
                old_value    TEXT    NOT NULL CHECK(length(old_value) >= 1),
                new_value    TEXT    NOT NULL CHECK(length(new_value) >= 1),
                workspace_id INTEGER,
                repo_id      INTEGER,
                job_id       TEXT,
                created_at   TEXT    NOT NULL
            ) STRICT;
            CREATE INDEX IF NOT EXISTS rename_map_kind_old_idx ON rename_map(kind, old_value);
        )sql";

        // The job step. One row per long job, kept
        // across a restart. source 'task' is a TaskRegistry run (index, ingest, embed). It gets a start row and a
        // final summary row: counts and warning/error samples in report_json, nothing more, never resumable.
        // source 'runner' is a phased job of Storage::JobRunner (a migration). Its life: dry_run ->
        // awaiting_confirmation -> prepared -> running -> done, or interrupted (a restart, or a cancel while it
        // runs; resume continues at `phase` / `phase_cursor`), failed, cancelled, or undone (reversed by its inverse
        // job). phase_cursor and batches move in the SAME transaction as the batch they follow, so a
        // batch is either committed with its cursor or not at all. owner_pid + owner_start_token name the process
        // running the row, and the boot reconcile closes only a row whose owner is gone. repos_json is the repo
        // names the job touches. A runner job holds them while prepared, running, interrupted or failed (the hold
        // itself is in memory, TaskRegistry, and is re-taken at boot from these rows). backup_path is the verified
        // database copy taken before the first writing phase. Storage/JobStore is the only writer. No FKs: a job
        // row outlives what it names. Additive, no backfill, no down-step. ONE STRICT IF NOT EXISTS DDL run by
        // BOTH the fresh-create path and the step, so a replay is a no-op. Its rung is THIS constant and nothing
        // else in this file (plus kSchemaVersion in Schema.hpp).
        constexpr int kJobStep = 141;
        constexpr std::string_view kJobDdl = R"sql(
            CREATE TABLE IF NOT EXISTS job (
                job_id            TEXT    NOT NULL PRIMARY KEY CHECK(length(job_id) >= 1),
                kind              TEXT    NOT NULL CHECK(length(kind) >= 1),
                source            TEXT    NOT NULL CHECK(source IN ('task','runner')),
                status            TEXT    NOT NULL CHECK(status IN ('dry_run','awaiting_confirmation','prepared','running','interrupted','failed','done','undone','cancelled')),
                description       TEXT,
                repos_json        TEXT    NOT NULL DEFAULT '[]',
                params_json       TEXT    NOT NULL DEFAULT '{}',
                report_json       TEXT,
                expected_count    INTEGER,
                phase             TEXT,
                phase_cursor      TEXT,
                batches           INTEGER NOT NULL DEFAULT 0 CHECK(batches >= 0),
                backup_path       TEXT,
                created_by        TEXT,
                created_at        TEXT    NOT NULL,
                started_at        TEXT,
                finished_at       TEXT,
                updated_at        TEXT    NOT NULL,
                warning_count     INTEGER NOT NULL DEFAULT 0 CHECK(warning_count >= 0),
                error_count       INTEGER NOT NULL DEFAULT 0 CHECK(error_count >= 0),
                error             TEXT,
                owner_pid         INTEGER,
                owner_start_token INTEGER
            ) STRICT;
            CREATE INDEX IF NOT EXISTS job_status_idx ON job(status);
            CREATE INDEX IF NOT EXISTS job_created_idx ON job(created_at);
            CREATE INDEX IF NOT EXISTS job_updated_idx ON job(updated_at);
        )sql";

        // The repo-link step: repo_link -- a workspace sees into ONE repo of another
        // workspace, files only. from_workspace_id "sees
        // into" to_repo_id: one direction, one hop (the repo's own workspace and that workspace's links are never
        // read through it), read only, admin only (the API route enforces it, like workspace_link). Feeds the FILE and
        // SYMBOL read paths only (WorkspaceStore's repo_link_repo_ids / file_visible_repo_ids / repo_link_targets: the
        // search scope's file and symbol arms, the graph, the attachment scope); it is NOT read by visible_repo_ids or
        // linked_repo_ids, never an allowed-workspace set and never workspace_visible_to, so no memory, work row or
        // workspace page of the repo's workspace crosses it (see WorkspaceStore.hpp beside repo_link_repo_ids). Both ends CASCADE: a
        // link never outlives its workspace or its repo (delete_workspace also deletes it explicitly, so the
        // result does not depend on PRAGMA foreign_keys). Storage/WorkspaceStore is the only writer (plus the
        // merge_workspace job's links phase). Additive, no backfill, no down-step. ONE STRICT IF NOT EXISTS DDL run
        // by BOTH the fresh-create path and the step, so a replay is a no-op. Its rung is THIS constant and nothing
        // else in this file (plus kSchemaVersion in Schema.hpp).
        constexpr int kRepoLinkStep = 142;
        constexpr std::string_view kRepoLinkDdl = R"sql(
            CREATE TABLE IF NOT EXISTS repo_link (
                from_workspace_id INTEGER NOT NULL REFERENCES workspace(workspace_id) ON DELETE CASCADE,
                to_repo_id        INTEGER NOT NULL REFERENCES repo(repo_id) ON DELETE CASCADE,
                created_by        INTEGER REFERENCES principal(principal_id) ON DELETE SET NULL,
                created_at        TEXT    NOT NULL,
                PRIMARY KEY(from_workspace_id, to_repo_id)
            ) STRICT;
            CREATE INDEX IF NOT EXISTS repo_link_to_repo_idx ON repo_link(to_repo_id);
        )sql";
        // The api-resume step: the durable auto-resume record of a
        // session whose turn the harness gave up on a model API error -- the v104 rotation_* shape. api_resume_state
        // is plain TEXT (NULL = no episode; scheduled | resuming | gave_up | needs_owner | cancelled, the vocabulary
        // in AgentSessionStore.hpp), api_resume_attempts the resume turns sent this episode, api_resume_class the
        // TranscriptEvents::api_error_class_name of the error, api_resume_first_error_at the moment the harness first
        // gave up (UTC "YYYY-MM-DD HH:MM:SS"), api_resume_next_at the due time of the next resume, api_resume_last_error
        // the newest error text, api_resume_day_count / api_resume_day ("YYYY-MM-DD") the per-session per-day flap
        // guard. Storage/AgentSessionStore writes them (set_api_resume_state) and the row read carries them (no extra
        // query). Additive, nullable or DEFAULT 0, no FK, no backfill. ONE array run by BOTH the fresh-create path and
        // the step (pragma_table_info-guarded there), so a replay is a no-op. Its rung is THIS constant and nothing
        // else in this file (plus kSchemaVersion in Schema.hpp).
        constexpr int kApiResumeStep = 143;
        constexpr std::array<std::pair<std::string_view, std::string_view>, 8> kAgentSessionApiResumeColumns{{
            {"api_resume_state", "ALTER TABLE agent_session ADD COLUMN api_resume_state TEXT;"},
            {"api_resume_attempts", "ALTER TABLE agent_session ADD COLUMN api_resume_attempts INTEGER NOT NULL DEFAULT 0;"},
            {"api_resume_class", "ALTER TABLE agent_session ADD COLUMN api_resume_class TEXT;"},
            {"api_resume_first_error_at", "ALTER TABLE agent_session ADD COLUMN api_resume_first_error_at TEXT;"},
            {"api_resume_next_at", "ALTER TABLE agent_session ADD COLUMN api_resume_next_at TEXT;"},
            {"api_resume_last_error", "ALTER TABLE agent_session ADD COLUMN api_resume_last_error TEXT;"},
            {"api_resume_day_count", "ALTER TABLE agent_session ADD COLUMN api_resume_day_count INTEGER NOT NULL DEFAULT 0;"},
            {"api_resume_day", "ALTER TABLE agent_session ADD COLUMN api_resume_day TEXT;"},
        }};

        // The task-deliverable step: task_deliverable --
        // what a task hands over, declared by its agent (or a person), checked by the daemon. path is the absolute,
        // canonical path ('/' separated) as declared, the row's key within its task; repo_id + repo_path name the
        // registered repo whose local_root holds it (the deepest), NULL when none -- the read joins the repo's live
        // local_root with repo_path, so a moved repo still finds its file. kind file|folder; size_bytes, sha256 (a file up
        // to the content route's whole-file cap, else NULL), modified_ns (ns since 1970, UTC) and entry_count (a folder's
        // direct entries) are the measures AT DECLARATION, the read compares against them (present | changed | missing).
        // path_only 1 = outside every content root: Kaarne cannot open it. declared_by / removed_by are
        // "session:<id>" | "principal:<id>" | "operator" (no FK: a row outlives a deleted session); source
        // declared|accepted|human; a removed row keeps its removed_at and is no longer listed. Storage/TaskDeliverableStore
        // is the only writer. The same step adds agent_session_touched_file.written (a later step fills it; NULL = not recorded,
        // every row before that step). Additive, no backfill, no down-step. ONE STRICT IF NOT EXISTS DDL and one ALTER string
        // run by BOTH the fresh-create path and the step (the ALTER pragma_table_info-guarded there), so a replay is a
        // no-op. Its rung is THIS constant and nothing else in this file (plus kSchemaVersion in Schema.hpp).
        constexpr int kTaskDeliverableStep = 144;
        constexpr std::string_view kTaskDeliverableDdl = R"sql(
            CREATE TABLE IF NOT EXISTS task_deliverable (
                task_id      TEXT    NOT NULL REFERENCES task(task_id) ON DELETE CASCADE,
                path         TEXT    NOT NULL CHECK(length(path) >= 1),
                repo_id      INTEGER REFERENCES repo(repo_id) ON DELETE SET NULL,
                repo_path    TEXT,
                kind         TEXT    NOT NULL CHECK(kind IN ('file','folder')),
                title        TEXT,
                ordinal      INTEGER NOT NULL CHECK(ordinal >= 1),
                size_bytes   INTEGER,
                sha256       TEXT,
                modified_ns  INTEGER,
                entry_count  INTEGER,
                path_only    INTEGER NOT NULL DEFAULT 0 CHECK(path_only IN (0,1)),
                declared_by  TEXT    NOT NULL,
                declared_at  TEXT    NOT NULL,
                source       TEXT    NOT NULL CHECK(source IN ('declared','accepted','human')),
                removed_by   TEXT,
                removed_at   TEXT,
                PRIMARY KEY(task_id, path)
            ) STRICT;
        )sql";
        constexpr std::string_view kTouchedFileWrittenColumn = "written";
        constexpr std::string_view kTouchedFileWrittenDdl =
            "ALTER TABLE agent_session_touched_file ADD COLUMN written INTEGER CHECK(written IN (0,1));";

        // The work-change-counter step:
        // kaarne_meta['work_change_counter'] plus AFTER INSERT / UPDATE / DELETE triggers on every table of
        // kWorkChangeCounterTables that add 1 to it in the writer's own transaction, whichever process writes -- the
        // ETag GET /api/work/questions and GET /api/work/plans answer 304 from (WorkChangeCounter.hpp has the
        // contract). ONE function, install_work_change_counter, holds the DDL (SQLite triggers FOR EACH ROW, Postgres a
        // plpgsql function and FOR EACH STATEMENT triggers): run by fresh-create, by this step and after every migration
        // walk (ensure_schema below), idempotent (IF NOT EXISTS / OR REPLACE / ON CONFLICT DO NOTHING), so a replay
        // neither duplicates a trigger nor resets the counter. The row is seeded at a random value, no backfill
        // otherwise, no down-step. Dual-dialect. Its rung is THIS constant and nothing else in this file (plus
        // kSchemaVersion in Schema.hpp).
        constexpr int kWorkChangeCounterStep = 145;

        // The repo content-profile step:
        // what a repo holds -- code or documents -- as a label the interface shows. content_profile_json is the detector's
        // guess ({profile, reasons[]}, Build::ContentProfile), cached here when an index run ends; content_profile_override is
        // 'code' | 'documents' set by hand by a Maintainer through PATCH /api/repos/:id, NULL = the guess stands (the guess
        // and its reasons stay beside an override). Both nullable TEXT, no CHECK (Storage/RepoStore validates the override),
        // no FK, no backfill: the daemon fills the guess for rows that have none in the background. Nothing in launch,
        // worktree, gate, merge or index reads either column. ONE array run by BOTH the fresh-create path and the step
        // (pragma_table_info-guarded there), so a replay is a no-op. Dual-dialect. Its rung is THIS constant and nothing else
        // in this file (plus kSchemaVersion in Schema.hpp).
        constexpr int kRepoContentProfileStep = 146;

        // 147 was the meta table's view-drop step; removed it
        // with its rung constant. The number stays taken: apply_migrations skips by to_version, so no list entry is needed.
        // The kept-row record step: file_kept holds ONE row per tracked file row that an index run KEPT as missing
        // (it looks moved: a file with its content or file name exists elsewhere) where the tool before this step
        // forgot it. kept_at = the UTC time of the
        // first keep ("missing since"). Written only by Storage::record_kept (a matched insert: file_id AND path AND
        // content still as the run saw them), cleared by forget_deleted_file (explicitly, and by the cascade),
        // move_file_row and index_file (the same content again). The FK cascades: a record never outlives its row. Additive,
        // no backfill (nothing was kept before this step), no down-step. ONE STRICT IF NOT EXISTS DDL run by BOTH the
        // fresh-create path and the step, so a replay is a no-op. Dual-dialect. Its rung is THIS constant and nothing else
        // in this file (plus kSchemaVersion in Schema.hpp).
        // The DDL itself is kFileKeptDdl in Schema.hpp (the render test pins its Postgres form).
        constexpr int kFileKeptStep = 148;
        constexpr std::array<std::pair<std::string_view, std::string_view>, 2> kRepoContentProfileColumns{{
            {"content_profile_json", "ALTER TABLE repo ADD COLUMN content_profile_json TEXT;"},
            {"content_profile_override", "ALTER TABLE repo ADD COLUMN content_profile_override TEXT;"},
        }};

        // Fills every NULL repo.repo_key (see kRepoNamesStep). Rows are read first and written after, so no
        // statement is stepped while another writes (the Postgres driver's rule too). Order, for a
        // deterministic clash fallback: keys already set are reserved first; then every repo whose
        // root_path already IS its live name (slug + "/" + derived key: it keeps the name it has today),
        // then the rest (a repo assign_repo moved, whose root_path names another workspace), each group in
        // repo_id order.
        [[nodiscard]] std::expected<void, Error> backfill_repo_keys(Database& conn)
        {
            struct Row
            {
                std::int64_t repo_id{};
                std::optional<std::int64_t> workspace_id;
                std::string root_path;
                std::optional<std::string> repo_key;
                bool natural = false; // root_path == slug + "/" + derived_repo_key(root_path)
            };
            std::vector<Row> rows;
            {
                auto select = Statement::create(conn,
                                                "SELECT r.repo_id, r.workspace_id, r.root_path, r.repo_key, w.slug FROM repo r "
                                                "LEFT JOIN workspace w ON w.workspace_id = r.workspace_id ORDER BY r.repo_id");
                if (!select)
                {
                    return std::unexpected(select.error());
                }
                for (;;)
                {
                    auto row = select->step();
                    if (!row)
                    {
                        return std::unexpected(row.error());
                    }
                    if (!*row)
                    {
                        break;
                    }
                    rows.push_back(Row{
                        .repo_id = select->column_int64(0),
                        .workspace_id = select->column_is_null(1) ? std::nullopt : std::optional<std::int64_t>(select->column_int64(1)),
                        .root_path = select->column_text(2),
                        .repo_key = select->column_is_null(3) ? std::nullopt : std::optional<std::string>(select->column_text(3)),
                    });
                    auto& added = rows.back();
                    added.natural = !select->column_is_null(4) &&
                                    added.root_path == select->column_text(4) + "/" + derived_repo_key(added.root_path);
                }
            }
            std::stable_partition(rows.begin(), rows.end(), [](const Row& row) { return row.natural; });
            // (workspace_id, key) pairs already taken; a NULL workspace_id never clashes (UNIQUE treats NULLs as distinct).
            std::unordered_set<std::string> taken;
            const auto slot = [](std::int64_t workspace_id, std::string_view key) { return std::to_string(workspace_id) + "\n" + std::string(key); };
            for (const auto& row : rows)
            {
                if (row.repo_key && row.workspace_id)
                {
                    taken.insert(slot(*row.workspace_id, *row.repo_key));
                }
            }
            for (const auto& row : rows)
            {
                if (row.repo_key)
                {
                    continue;
                }
                std::string key = derived_repo_key(row.root_path);
                if (row.workspace_id)
                {
                    if (taken.contains(slot(*row.workspace_id, key)))
                    {
                        key = row.root_path;
                    }
                    if (taken.contains(slot(*row.workspace_id, key)))
                    {
                        key = row.root_path + "~" + std::to_string(row.repo_id);
                    }
                    taken.insert(slot(*row.workspace_id, key));
                }
                auto update = Statement::create(conn, "UPDATE repo SET repo_key = ? WHERE repo_id = ? AND repo_key IS NULL");
                if (!update)
                {
                    return std::unexpected(update.error());
                }
                if (auto r = update->bind(1, key); !r)
                {
                    return std::unexpected(r.error());
                }
                if (auto r = update->bind(2, row.repo_id); !r)
                {
                    return std::unexpected(r.error());
                }
                if (auto r = update->step(); !r)
                {
                    return std::unexpected(r.error());
                }
            }
            return {};
        }
        constexpr std::string_view kAgentSessionStatusCheckBefore = "CHECK(status IN ('running', 'exited', 'killed'))";
        constexpr std::string_view kAgentSessionStatusCheckAfter = "CHECK(status IN ('running', 'exited', 'killed', 'sleeping'))";

        // nullable daily cap, no backfill.
        constexpr std::string_view kEndpointDailyBudgetColumnDdl =
            "ALTER TABLE endpoint ADD COLUMN daily_token_budget INTEGER;";

        // ---- v122 --
        // channel_member.added_by, nullable TEXT: how the member got in.
        // 'join' = it joined (or created the channel) itself; 'added' = a
        // Maintainer/admin added it; 'mention' = a HUMAN's @mention of a
        // session that was not a member invited it (append_channel_post).
        // NULL = every pre-v122 row (unknown). No backfill. ONE string run by
        // the fresh-create path and the v122 step (pragma_table_info-guarded
        // there), so a replay is a no-op.
        constexpr std::string_view kChannelMemberAddedByColumnDdl =
            "ALTER TABLE channel_member ADD COLUMN added_by TEXT CHECK(added_by IS NULL OR added_by IN ('join','added','mention'));";

        // channel_post.client_post_id, nullable TEXT: the
        // composer's per-submit-attempt id. The partial UNIQUE index makes a
        // retried or double-fired POST /api/channels/:ch/posts idempotent per
        // (channel, author kind, author): the author is the principal id or
        // the session id, whichever the row carries (an expression, since one
        // of the two is always NULL). NULL = every pre-v123 post and every
        // post whose writer sent no id (agent-session posts); no backfill.
        // ONE string (column + index) run by the fresh-create path and the
        // v123 step (pragma_table_info-guarded there), so a replay is a no-op.
        constexpr std::string_view kChannelPostClientIdDdl =
            "ALTER TABLE channel_post ADD COLUMN client_post_id TEXT;"
            "CREATE UNIQUE INDEX IF NOT EXISTS channel_post_client_post_id_uidx ON channel_post("
            "channel_id, author_kind, COALESCE(author_session_id, CAST(author_principal_id AS TEXT)), client_post_id) "
            "WHERE client_post_id IS NOT NULL;";

        // ---- v128 -- a declared organisation as append-only raw revisions
        // (Storage/OrgChartStore owns every statement), the v113 brief pattern:
        //   org_chart           one row per (workspace, name); kind, enforcement
        //                       and workspace_default restate revision 1 and are
        //                       never rewritten. A workspace has at most one
        //                       default chart (the partial UNIQUE index).
        //   org_chart_revision  one row per (chart, revision N >= 1): the raw
        //                       JSON, the lowercase hex sha256 OF those bytes,
        //                       the author (a principal id, NULL = the operator;
        //                       no FK, the role_policy_revision convention) and
        //                       an optional note. Never updated, never deleted.
        // Timestamps are bound from C++ (portable subset). `kind` carries no
        // CHECK: the parser holds its closed set, widening it needs no step.
        // Additive, no backfill. ONE string run by BOTH the fresh-create path and
        // the step; IF NOT EXISTS throughout, so a replay is a no-op.
        constexpr std::string_view kOrgChartDdl = R"sql(
            CREATE TABLE IF NOT EXISTS org_chart (
                chart_id          INTEGER PRIMARY KEY,
                workspace_id      INTEGER NOT NULL REFERENCES workspace(workspace_id),
                name              TEXT    NOT NULL CHECK(length(name) BETWEEN 1 AND 200),
                kind              TEXT    NOT NULL,
                enforcement       TEXT    NOT NULL CHECK(enforcement IN ('enforce','advise')),
                workspace_default INTEGER NOT NULL DEFAULT 0 CHECK(workspace_default IN (0,1)),
                created_by        INTEGER,
                created_at        TEXT    NOT NULL,
                UNIQUE (workspace_id, name)
            ) STRICT;
            CREATE UNIQUE INDEX IF NOT EXISTS org_chart_workspace_default_uidx ON org_chart(workspace_id) WHERE workspace_default = 1;
            CREATE TABLE IF NOT EXISTS org_chart_revision (
                id          INTEGER PRIMARY KEY,
                chart_id    INTEGER NOT NULL REFERENCES org_chart(chart_id),
                revision    INTEGER NOT NULL CHECK(revision >= 1),
                raw         TEXT    NOT NULL,
                sha256      TEXT    NOT NULL CHECK(length(sha256) = 64),
                author_id   INTEGER,
                created_at  TEXT    NOT NULL,
                note        TEXT,
                UNIQUE (chart_id, revision)
            ) STRICT;
        )sql";

        // ---- v124 -- wake_event, the durable queue of
        // "go look" events for a SLEEPING lead (Storage/WakeEventStore).
        // kind: the ten kinds. Target: target_session_id (the lead to wake)
        // and/or target_node (a chart node id); target_key is the
        // derived identity ("s:<session>" else "n:<node>") the pending unique
        // index and list_ready key on. subject_id: the session / attestation /
        // lane / question / mailbox id the event is about; payload: a
        // one-liner of ids, <= 200, never content. updated_at/repeat_count:
        // the newest record and how many times the same (kind, subject,
        // target) was recorded while still undelivered (the partial UNIQUE
        // index makes that ONE row). delivered_at NULL = still to deliver;
        // attempts/next_attempt_at: the retry backoff (the rotation-attempt
        // pattern, v104). No FKs on purpose: an event outlives the session it
        // names. Additive, no backfill. ONE STRICT IF NOT EXISTS DDL run by
        // BOTH the fresh-create path and the v124 step, so a replay is a no-op.
        constexpr std::string_view kWakeEventDdl = R"sql(
            CREATE TABLE IF NOT EXISTS wake_event (
                event_id          INTEGER PRIMARY KEY AUTOINCREMENT,
                kind              TEXT    NOT NULL CHECK(kind IN ('report','attestation','lane','question','message','child','budget','timer','flow','poke')),
                target_session_id TEXT,
                target_node       TEXT,
                target_key        TEXT    NOT NULL CHECK(length(target_key) >= 3),
                subject_id        TEXT    NOT NULL CHECK(length(subject_id) BETWEEN 1 AND 200),
                payload           TEXT    NOT NULL DEFAULT '' CHECK(length(payload) <= 200),
                created_at        TEXT    NOT NULL,
                updated_at        TEXT    NOT NULL,
                repeat_count      INTEGER NOT NULL DEFAULT 1 CHECK(repeat_count >= 1),
                delivered_at      TEXT,
                attempts          INTEGER NOT NULL DEFAULT 0 CHECK(attempts >= 0),
                next_attempt_at   TEXT,
                CHECK(target_session_id IS NOT NULL OR target_node IS NOT NULL)
            ) STRICT;
            CREATE UNIQUE INDEX IF NOT EXISTS wake_event_pending_uidx ON wake_event(kind, subject_id, target_key) WHERE delivered_at IS NULL;
            CREATE INDEX IF NOT EXISTS wake_event_target_idx ON wake_event(target_key, delivered_at, event_id);
        )sql";

        // ---- v115 -- the bookkeeping behind
        // Storage/MemoryRetention.hpp's purge of long-superseded memories.
        // memory_retention: one row per memory with a retention clock --
        // superseded_at (when it was superseded; written by remember/
        // update_memory and, as a backstop, by the sweep itself) and
        // last_got_at (the last exact-id read, record_memory_access).
        // memory_tombstone: what stays of a purged memory ({id, title,
        // supersededBy} plus its scope/visibility so a reader can apply the
        // same visibility rule), so an id named by a work_link or by an
        // older tombstone's superseded_by never dangles. No FKs on purpose:
        // a tombstone outlives its row by definition, and memory_retention
        // must never block a memory delete (the purge removes it first
        // anyway). Timestamps are "YYYY-MM-DD HH:MM:SS" UTC text, computed
        // in C++ and bound. ONE string run by the fresh-create path and the
        // v115 step; IF NOT EXISTS throughout, so a replay is a no-op.
        constexpr std::string_view kMemoryRetentionDdl = R"sql(
            CREATE TABLE IF NOT EXISTS memory_retention (
                memory_id     TEXT PRIMARY KEY,
                superseded_at TEXT,
                last_got_at   TEXT
            );
            CREATE TABLE IF NOT EXISTS memory_tombstone (
                memory_id     TEXT PRIMARY KEY,
                kind          TEXT NOT NULL,
                title         TEXT NOT NULL,
                superseded_by TEXT,
                visibility    TEXT NOT NULL DEFAULT 'workspace',
                author_id     INTEGER,
                workspace_id  INTEGER,
                repo_id       INTEGER,
                created_at    TEXT,
                pruned_at     TEXT NOT NULL
            );
        )sql";

        // The v115 step's backfill: every memory ALREADY superseded when the
        // step runs gets superseded_at = the migration time (the true time is
        // not recorded anywhere before v115). Conservative on purpose: the
        // retention clock of every pre-existing superseded memory starts at
        // the upgrade, so the first automatic purge can happen no earlier
        // than one full retention period later. Idempotent (DO NOTHING).
        [[nodiscard]] std::expected<void, Error> backfill_memory_retention(Database& db)
        {
            const auto now = std::chrono::floor<std::chrono::seconds>(std::chrono::system_clock::now());
            const std::string stamp = std::format("{:%Y-%m-%d %H:%M:%S}", now);
            auto stmt = Statement::create(
                db,
                "INSERT INTO memory_retention (memory_id, superseded_at) "
                "SELECT memory_id, ? FROM memory WHERE superseded_by IS NOT NULL "
                "ON CONFLICT(memory_id) DO NOTHING");
            if (!stmt)
            {
                return std::unexpected(stmt.error());
            }
            if (auto r = stmt->bind(1, stamp); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = stmt->step(); !r)
            {
                return std::unexpected(r.error());
            }
            return {};
        }

        // The v117 step's rename pass. Endpoints are walked in (created_at,
        // endpoint_id) order -- fully deterministic -- grouped by the
        // normalised label (lower(trim(label))). The first of a group keeps its
        // label; each later one becomes "<trimmed label> (2)", "(3)", ... taking
        // the first suffix whose normalised form is free (no endpoint holds it,
        // nor an earlier rename of this pass). Every rename is written to
        // server.log. Idempotent: with no duplicates it changes nothing.
        [[nodiscard]] std::expected<void, Error> dedupe_endpoint_labels(Database& db)
        {
            struct Row
            {
                std::string id;
                std::string label;
                std::string norm;
            };
            std::vector<Row> rows;
            {
                auto stmt = Statement::create(
                    db, "SELECT endpoint_id, label, lower(trim(label)) FROM endpoint ORDER BY created_at, endpoint_id");
                if (!stmt)
                {
                    return std::unexpected(stmt.error());
                }
                for (;;)
                {
                    auto more = stmt->step();
                    if (!more)
                    {
                        return std::unexpected(more.error());
                    }
                    if (!*more)
                    {
                        break;
                    }
                    rows.push_back(Row{stmt->column_text(0), stmt->column_text(1), stmt->column_text(2)});
                }
            }
            std::unordered_set<std::string> taken; // normalised labels in use after this pass
            std::vector<const Row*> duplicates;
            for (const auto& row : rows)
            {
                if (!taken.insert(row.norm).second)
                {
                    duplicates.push_back(&row);
                }
            }
            const auto is_space = [](char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r'; };
            for (const Row* row : duplicates)
            {
                std::string base = row->label;
                while (!base.empty() && is_space(base.front()))
                {
                    base.erase(base.begin());
                }
                while (!base.empty() && is_space(base.back()))
                {
                    base.pop_back();
                }
                std::string candidate;
                for (int n = 2;; ++n)
                {
                    candidate = base + " (" + std::to_string(n) + ")";
                    auto norm = Statement::create(db, "SELECT lower(trim(?))");
                    if (!norm)
                    {
                        return std::unexpected(norm.error());
                    }
                    if (auto r = norm->bind(1, candidate); !r)
                    {
                        return std::unexpected(r.error());
                    }
                    auto got = norm->step();
                    if (!got)
                    {
                        return std::unexpected(got.error());
                    }
                    if (taken.insert(norm->column_text(0)).second)
                    {
                        break;
                    }
                }
                auto update = Statement::create(db, "UPDATE endpoint SET label = ? WHERE endpoint_id = ?");
                if (!update)
                {
                    return std::unexpected(update.error());
                }
                if (auto r = update->bind(1, candidate); !r)
                {
                    return std::unexpected(r.error());
                }
                if (auto r = update->bind(2, row->id); !r)
                {
                    return std::unexpected(r.error());
                }
                if (auto r = update->step(); !r)
                {
                    return std::unexpected(r.error());
                }
                kaarne::append_server_log_line("schema v117: endpoint label renamed (duplicate) endpoint=" + row->id + " \"" + row->label +
                                              "\" -> \"" + candidate + "\"");
            }
            return {};
        }

        [[nodiscard]] std::expected<void, Error> set_schema_version(Database& db, int version)
        {
            // The ledger table meta_table() finds (kMetaTable, the only name this build reads).
            auto table = meta_table(db);
            if (!table)
            {
                return std::unexpected(table.error());
            }
            auto record_version = Statement::create(
                db,
                "INSERT INTO " + std::string(table->value_or(kMetaTable)) + " (key, value) VALUES ('schema_version', ?) "
                "ON CONFLICT(key) DO UPDATE SET value = excluded.value");
            if (!record_version)
            {
                return std::unexpected(record_version.error());
            }
            if (auto r = record_version->bind(1, std::to_string(version)); !r)
            {
                return r;
            }
            if (auto r = record_version->step(); !r)
            {
                return std::unexpected(r.error());
            }
            return {};
        }

        [[nodiscard]] std::expected<void, Error> exec_repoint(Database& conn, std::string_view sql, std::int64_t new_value, std::int64_t old_value)
        {
            auto stmt = Statement::create(conn, sql);
            if (!stmt)
            {
                return std::unexpected(stmt.error());
            }
            if (auto r = stmt->bind(1, new_value); !r)
            {
                return r;
            }
            if (auto r = stmt->bind(2, old_value); !r)
            {
                return r;
            }
            if (auto r = stmt->step(); !r)
            {
                return std::unexpected(r.error());
            }
            return {};
        }

        // Merges `losing`'s file-scoped rows onto `canonical` and removes
        // `losing` — called once per non-canonical member of a case-variant
        // duplicate group (see migrate_v9_normalize_paths below). Never
        // touches `symbol`/`symbol_occurrence` (the history source) —
        // neither references file_id at all.
        [[nodiscard]] std::expected<void, Error> repoint_and_delete_losing_file(Database& conn, std::int64_t losing_file_id, std::int64_t canonical_file_id)
        {
            // file_include's PK is (src_file_id, include_text) — drop any
            // row under `losing` that would collide with canonical's own
            // once re-pointed, so the UPDATE below can't violate it.
            // dst_file_id isn't part of the PK, so it's always safe to
            // re-point unconditionally.
            auto dedup_conflicts = Statement::create(
                conn,
                "DELETE FROM file_include WHERE src_file_id = ? AND include_text IN "
                "(SELECT include_text FROM file_include WHERE src_file_id = ?)");
            if (!dedup_conflicts)
            {
                return std::unexpected(dedup_conflicts.error());
            }
            if (auto r = dedup_conflicts->bind(1, losing_file_id); !r)
            {
                return r;
            }
            if (auto r = dedup_conflicts->bind(2, canonical_file_id); !r)
            {
                return r;
            }
            if (auto r = dedup_conflicts->step(); !r)
            {
                return std::unexpected(r.error());
            }

            if (auto r = exec_repoint(conn, "UPDATE file_include SET src_file_id = ? WHERE src_file_id = ?", canonical_file_id, losing_file_id); !r)
            {
                return r;
            }
            if (auto r = exec_repoint(conn, "UPDATE file_include SET dst_file_id = ? WHERE dst_file_id = ?", canonical_file_id, losing_file_id); !r)
            {
                return r;
            }
            // symbol_current has no uniqueness on file_id (PK is symbol_id
            // alone) — always safe to re-point, even before the dedup pass
            // that follows collapses any now-colocated duplicates.
            if (auto r = exec_repoint(conn, "UPDATE symbol_current SET file_id = ? WHERE file_id = ?", canonical_file_id, losing_file_id); !r)
            {
                return r;
            }

            auto delete_file_state = Statement::create(conn, "DELETE FROM file_state WHERE file_id = ?");
            if (!delete_file_state)
            {
                return std::unexpected(delete_file_state.error());
            }
            if (auto r = delete_file_state->bind(1, losing_file_id); !r)
            {
                return r;
            }
            if (auto r = delete_file_state->step(); !r)
            {
                return std::unexpected(r.error());
            }

            auto delete_file = Statement::create(conn, "DELETE FROM file WHERE file_id = ?");
            if (!delete_file)
            {
                return std::unexpected(delete_file.error());
            }
            if (auto r = delete_file->bind(1, losing_file_id); !r)
            {
                return r;
            }
            if (auto r = delete_file->step(); !r)
            {
                return std::unexpected(r.error());
            }
            return {};
        }

        // Rewrites every row's `path` column in `table` (one of "file",
        // "symbol", "symbol_current") through normalize_path — row-by-row
        // because normalize_path is a C++ function, not expressible in
        // SQL. Acceptable for a one-time migration over a locally-sized
        // index (thousands, not millions, of rows). Uses the implicit
        // `rowid` rather than each table's differently-named/typed primary
        // key, since all three still have one (none is WITHOUT ROWID).
        [[nodiscard]] std::expected<void, Error> rewrite_path_column(Database& conn, std::string_view table)
        {
            struct Row
            {
                std::int64_t rowid;
                std::string path;
            };
            std::vector<Row> rows;
            {
                auto select = Statement::create(conn, "SELECT rowid, path FROM " + std::string(table));
                if (!select)
                {
                    return std::unexpected(select.error());
                }
                while (true)
                {
                    auto has_row = select->step();
                    if (!has_row)
                    {
                        return std::unexpected(has_row.error());
                    }
                    if (!*has_row)
                    {
                        break;
                    }
                    rows.push_back(Row{select->column_int64(0), select->column_text(1)});
                }
            }

            auto update = Statement::create(conn, "UPDATE " + std::string(table) + " SET path = ? WHERE rowid = ?");
            if (!update)
            {
                return std::unexpected(update.error());
            }
            for (const auto& row : rows)
            {
                std::string normalized = normalize_path(row.path);
                if (normalized == row.path)
                {
                    continue; // already normalized — skip the write
                }
                if (auto r = update->reset(); !r)
                {
                    return r;
                }
                if (auto r = update->bind(1, normalized); !r)
                {
                    return r;
                }
                if (auto r = update->bind(2, row.rowid); !r)
                {
                    return r;
                }
                if (auto r = update->step(); !r)
                {
                    return std::unexpected(r.error());
                }
            }
            return {};
        }

        // Collapses symbol_current rows left sharing (path, qualified_name,
        // kind) after rewrite_path_column has unified path text across old
        // drive-letter casings — keeps the row with the latest updated_at
        // (ties broken by the larger symbol_id, arbitrary but
        // deterministic), deletes the rest. Never touches `symbol` — see
        // migrate_v9_normalize_paths' own header comment for why that's
        // correct, not an oversight.
        [[nodiscard]] std::expected<void, Error> dedup_symbol_current(Database& conn)
        {
            struct Row
            {
                std::string symbol_id;
                std::string path;
                std::string qualified_name;
                std::string kind;
                std::string updated_at;
            };
            std::vector<Row> rows;
            {
                auto select = Statement::create(
                    conn,
                    "SELECT symbol_id, path, qualified_name, kind, COALESCE(updated_at, '') FROM symbol_current");
                if (!select)
                {
                    return std::unexpected(select.error());
                }
                while (true)
                {
                    auto has_row = select->step();
                    if (!has_row)
                    {
                        return std::unexpected(has_row.error());
                    }
                    if (!*has_row)
                    {
                        break;
                    }
                    rows.push_back(Row{
                        select->column_text(0),
                        select->column_text(1),
                        select->column_text(2),
                        select->column_text(3),
                        select->column_text(4),
                    });
                }
            }

            // `rows` is never resized again after this point, so pointers
            // into it stay valid for the lifetime of `winners` below.
            std::unordered_map<std::string, const Row*> winners;
            std::vector<std::string> losing_symbol_ids;
            for (const auto& row : rows)
            {
                const std::string key = row.path + "\x1f" + row.qualified_name + "\x1f" + row.kind;
                auto [it, inserted] = winners.try_emplace(key, &row);
                if (inserted)
                {
                    continue;
                }
                const Row* current_winner = it->second;
                const bool row_is_newer = row.updated_at > current_winner->updated_at ||
                                           (row.updated_at == current_winner->updated_at && row.symbol_id > current_winner->symbol_id);
                if (row_is_newer)
                {
                    losing_symbol_ids.push_back(current_winner->symbol_id);
                    it->second = &row;
                }
                else
                {
                    losing_symbol_ids.push_back(row.symbol_id);
                }
            }

            if (losing_symbol_ids.empty())
            {
                return {};
            }

            auto del = Statement::create(conn, "DELETE FROM symbol_current WHERE symbol_id = ?");
            if (!del)
            {
                return std::unexpected(del.error());
            }
            for (const auto& symbol_id : losing_symbol_ids)
            {
                if (auto r = del->reset(); !r)
                {
                    return r;
                }
                if (auto r = del->bind(1, symbol_id); !r)
                {
                    return r;
                }
                if (auto r = del->step(); !r)
                {
                    return std::unexpected(r.error());
                }
            }
            return {};
        }

        // v8 -> v9: rewrites a database indexed before
        // path normalization existed so it converges on the same shape a
        // fresh index would now produce — closes the exact bug diagnosed
        // live against Kaarne's own index:
        // 54 of 130 files, ~77% of all symbol rows, carried
        // case-variant duplicate `D:\...`/`d:\...` rows, and graph's calls
        // walk silently returned nothing whenever it resolved against the
        // stale one. Data-only migration — no DDL, so kSchemaDdl needs no
        // counterpart (a fresh database has zero rows to normalize).
        //
        // `symbol`/`symbol_occurrence` (the append-only history
        // source) are never deleted from here — only their `path` TEXT
        // column is rewritten in place (rewrite_path_column). They key on
        // path text + blob_id, never file_id, so normalizing the text
        // alone is enough to unify a file's history across its old
        // casings; the derived-history reconstruction groups by this
        // same path text. This is a deliberate correction: an earlier
        // draft of this migration collapsed duplicates by deleting the
        // losing row outright, which would have destroyed exactly the
        // per-file timeline the dashboard plans to expose — duplicate
        // rows can be genuinely different points in that file's
        // history (indexed at different times), not just noise.
        //
        // `symbol_current` (documented in kSchemaDdl's own header comment
        // as the disposable, rebuildable "denormalized hot-path
        // projection", vs. symbol/symbol_occurrence's "append-only truth")
        // DOES key on file_id and IS safe to prune duplicates from
        // directly (dedup_symbol_current).
        //
        // `file`/`file_state`/`file_include` have real constraints
        // (file.UNIQUE(repo_id, path)) that collide once paths are
        // normalized — merged onto the file_id with the latest
        // file_state.indexed_at (repoint_and_delete_losing_file).
        //
        // Order matters, in three phases: (1) merge file-level duplicates
        // first, re-pointing every symbol_current row for a losing file_id
        // onto its survivor, BEFORE deleting that file_id — otherwise a
        // surviving symbol_current row could be left dangling; (2) rewrite
        // path TEXT on file/symbol/symbol_current, now that every file_id
        // is already consolidated; (3) dedup symbol_current, now that path
        // text is unified across old casings so the (path, qualified_name,
        // kind) grouping key actually catches every duplicate.
        [[nodiscard]] std::expected<void, Error> migrate_v9_normalize_paths(Database& conn)
        {
            struct FileRow
            {
                std::int64_t file_id;
                std::int64_t repo_id;
                std::string path;
                std::string indexed_at;
            };

            std::vector<FileRow> files;
            {
                auto select = Statement::create(
                    conn,
                    "SELECT f.file_id, f.repo_id, f.path, COALESCE(fs.indexed_at, '') "
                    "FROM file f LEFT JOIN file_state fs ON fs.file_id = f.file_id");
                if (!select)
                {
                    return std::unexpected(select.error());
                }
                while (true)
                {
                    auto has_row = select->step();
                    if (!has_row)
                    {
                        return std::unexpected(has_row.error());
                    }
                    if (!*has_row)
                    {
                        break;
                    }
                    files.push_back(FileRow{
                        select->column_int64(0),
                        select->column_int64(1),
                        select->column_text(2),
                        select->column_text(3),
                    });
                }
            }

            // Group by (repo_id, normalized path) — `files` is never
            // resized again after this point, so the pointers stored here
            // stay valid for the rest of this function.
            std::unordered_map<std::string, std::vector<const FileRow*>> groups;
            for (const auto& f : files)
            {
                groups[std::to_string(f.repo_id) + "\x1f" + normalize_path(f.path)].push_back(&f);
            }

            for (const auto& [key, group] : groups)
            {
                if (group.size() < 2)
                {
                    continue; // no case-variant duplicates for this file
                }

                const FileRow* canonical = group.front();
                for (const auto* candidate : group)
                {
                    if (candidate->indexed_at > canonical->indexed_at ||
                        (candidate->indexed_at == canonical->indexed_at && candidate->file_id > canonical->file_id))
                    {
                        canonical = candidate;
                    }
                }

                for (const auto* losing : group)
                {
                    if (losing == canonical)
                    {
                        continue;
                    }
                    if (auto r = repoint_and_delete_losing_file(conn, losing->file_id, canonical->file_id); !r)
                    {
                        return r;
                    }
                }
            }

            if (auto r = rewrite_path_column(conn, "file"); !r)
            {
                return r;
            }
            if (auto r = rewrite_path_column(conn, "symbol"); !r)
            {
                return r;
            }
            if (auto r = rewrite_path_column(conn, "symbol_current"); !r)
            {
                return r;
            }
            return dedup_symbol_current(conn);
        }

        // v9 -> v10: adds file_line_fts (see kSchemaDdl's
        // own comment on this table for the full reasoning) and backfills
        // it from every text-mode file already in the database — the
        // whole point of building this leg on top of blobs that already
        // exist rather than a fresh directory walk. Only file_state rows
        // with analysis_mode = 'text' are backfilled (parseable files stay
        // symbol-search-only, same discipline index_file_lines' own write
        // site enforces going forward); a file_state row whose blob_id
        // can't be read back (shouldn't happen — blobs are never deleted —
        // but read_blob's own contract returns nullopt rather than
        // guaranteeing presence) is skipped rather than failing the whole
        // migration over one row.
        [[nodiscard]] std::expected<void, Error> migrate_v10_backfill_file_lines(Database& conn)
        {
            if (auto r = conn.execute(R"sql(
                CREATE VIRTUAL TABLE file_line_fts USING fts5(
                    file_id UNINDEXED,
                    line_no UNINDEXED,
                    text
                );
            )sql");
                !r)
            {
                return r;
            }

            struct TextFile
            {
                std::int64_t file_id;
                std::string blob_id;
            };
            std::vector<TextFile> text_files;
            {
                auto select = Statement::create(conn, "SELECT file_id, blob_id FROM file_state WHERE analysis_mode = 'text' AND blob_id IS NOT NULL");
                if (!select)
                {
                    return std::unexpected(select.error());
                }
                while (true)
                {
                    auto has_row = select->step();
                    if (!has_row)
                    {
                        return std::unexpected(has_row.error());
                    }
                    if (!*has_row)
                    {
                        break;
                    }
                    text_files.push_back(TextFile{select->column_int64(0), select->column_text(1)});
                }
            }

            for (const auto& text_file : text_files)
            {
                auto content = read_blob(conn, text_file.blob_id);
                if (!content)
                {
                    return std::unexpected(content.error());
                }
                if (!content->has_value())
                {
                    continue; // no blob to read back — skip this row rather than fail the migration
                }
                if (auto r = index_file_lines(conn, text_file.file_id, **content); !r)
                {
                    return r;
                }
            }
            return {};
        }

        // v55 -> v56 -- the one-time backfill for agent_session.turn_count/
        // tool_call_count/files_touched: every session that already has
        // transcript history gets its real totals computed once, here,
        // rather than starting at the column DEFAULT 0 and staying wrong
        // forever (every future call only ever ADDS a delta -- see
        // TranscriptCounters.cpp's own header comment -- so a wrong
        // starting point never self-corrects). "One-time" is enforced the
        // SAME way v10's own migrate_v10_backfill_file_lines above is:
        // apply_migrations skips any migration whose to_version is already
        // <= the database's recorded schema_version, so this body runs
        // exactly once per database, never again once it reaches v56.
        //
        // A STANDALONE counting loop next to the one
        // kaarne::Mcp::parse_turns_from_window (TranscriptParsing.cpp) runs
        // for the transcript/outline tools and routes -- not shared: Storage
        // must never depend on Mcp (the reverse of every real dependency in
        // this codebase), and this backfill only ever needs three integers
        // out of a session's full history, not the richer per-turn/tool-
        // call/label structure that helper builds for a human-facing read.
        // Both now decode lines through the one
        // Storage-side reader, Storage/TranscriptEvents. Counts only CLOSED
        // turns (a "type":"result" line seen) and every tool_use block
        // regardless -- matching sync_agent_session_counters' own going-
        // forward definition exactly, so a session's counters don't jump
        // the moment its next incremental drain tick runs.
        [[nodiscard]] std::expected<void, Error> migrate_v56_backfill_agent_session_counters(Database& conn)
        {
            std::vector<std::string> session_ids;
            {
                auto select = Statement::create(conn, "SELECT session_id FROM agent_session");
                if (!select)
                {
                    return std::unexpected(select.error());
                }
                while (true)
                {
                    auto has_row = select->step();
                    if (!has_row)
                    {
                        return std::unexpected(has_row.error());
                    }
                    if (!*has_row)
                    {
                        break;
                    }
                    session_ids.push_back(select->column_text(0));
                }
            }

            for (const auto& session_id : session_ids)
            {
                std::vector<std::pair<std::int64_t, std::string>> event_rows; // (event_id, body)
                {
                    auto select_events =
                        Statement::create(conn, "SELECT event_id, body FROM agent_transcript_event WHERE session_id = ? ORDER BY event_id");
                    if (!select_events)
                    {
                        return std::unexpected(select_events.error());
                    }
                    if (auto r = select_events->bind(1, session_id); !r)
                    {
                        return std::unexpected(r.error());
                    }
                    while (true)
                    {
                        auto has_row = select_events->step();
                        if (!has_row)
                        {
                            return std::unexpected(has_row.error());
                        }
                        if (!*has_row)
                        {
                            break;
                        }
                        event_rows.emplace_back(select_events->column_int64(0), select_events->column_text(1));
                    }
                }
                if (event_rows.empty())
                {
                    continue; // DEFAULT 0 already the honest answer for a session with no transcript at all
                }

                std::int64_t turn_count = 0;
                std::int64_t tool_call_count = 0;
                std::unordered_set<std::string> touched_files;
                std::int64_t last_closed_event_id = 0;

                std::string buf;
                for (const auto& [event_id, body] : event_rows)
                {
                    buf += body;
                }

                // lines decoded by the shared reader
                // (Storage/TranscriptEvents). The counting rules are the
                // original scan's: every Claude result counts a turn (this
                // backfill predates the local_command exclusion and keeps
                // counting it), every tool_use block counts a call whatever
                // its id/name, and a malformed block or a wrong-typed
                // input.file_path ends the line where the old scan threw.
                TranscriptEvents::LineAssembler assembler;
                for (const auto& line : assembler.feed(buf))
                {
                    for (const auto& event : TranscriptEvents::decode_line(line).events)
                    {
                        if (event.kind == TranscriptEvents::Kind::turn_end && TranscriptEvents::turn_end_closes_turn(event))
                        {
                            ++turn_count;
                        }
                        else if (event.kind == TranscriptEvents::Kind::tool_call)
                        {
                            ++tool_call_count;
                            if (event.file_path.wrong_type())
                            {
                                break;
                            }
                            if (event.file_path.ok() && !event.file_path.value.empty())
                            {
                                touched_files.insert(event.file_path.value);
                            }
                        }
                        else if (event.kind == TranscriptEvents::Kind::malformed_block)
                        {
                            break;
                        }
                    }
                }
                // The cursor a caller re-syncing later should resume from —
                // the newest row this backfill has already fully accounted
                // for. Same "everything through the LAST row" convention as
                // a full replay: a backfill sees the whole history in one
                // pass, so nothing is left trailing/in-flight the way a
                // live incremental tick sometimes leaves one open turn.
                last_closed_event_id = event_rows.back().first;

                for (const auto& file_path : touched_files)
                {
                    auto insert_file = Statement::create(
                        conn, "INSERT OR IGNORE INTO agent_session_touched_file (session_id, file_path) VALUES (?, ?)");
                    if (!insert_file)
                    {
                        return std::unexpected(insert_file.error());
                    }
                    if (auto r = insert_file->bind(1, session_id); !r)
                    {
                        return std::unexpected(r.error());
                    }
                    if (auto r = insert_file->bind(2, file_path); !r)
                    {
                        return std::unexpected(r.error());
                    }
                    if (auto r = insert_file->step(); !r)
                    {
                        return std::unexpected(r.error());
                    }
                }

                auto update = Statement::create(
                    conn,
                    "UPDATE agent_session SET turn_count = ?1, tool_call_count = ?2, files_touched = ?3, "
                    "counters_synced_event_id = ?4 WHERE session_id = ?5");
                if (!update)
                {
                    return std::unexpected(update.error());
                }
                if (auto r = update->bind(1, turn_count); !r)
                {
                    return std::unexpected(r.error());
                }
                if (auto r = update->bind(2, tool_call_count); !r)
                {
                    return std::unexpected(r.error());
                }
                if (auto r = update->bind(3, static_cast<std::int64_t>(touched_files.size())); !r)
                {
                    return std::unexpected(r.error());
                }
                if (auto r = update->bind(4, last_closed_event_id); !r)
                {
                    return std::unexpected(r.error());
                }
                if (auto r = update->bind(5, session_id); !r)
                {
                    return std::unexpected(r.error());
                }
                if (auto r = update->step(); !r)
                {
                    return std::unexpected(r.error());
                }
            }
            return {};
        }

        // Real migrations, applied in order to an existing database whose
        // schema_version is behind kSchemaVersion. Whenever an entry is
        // added here, kSchemaDdl above must also be updated to produce that
        // same end shape directly — a fresh database is created from
        // kSchemaDdl in one shot (see ensure_schema below) rather than
        // replaying every historical migration, so kSchemaDdl always has to
        // describe the CURRENT schema, not the original one. (v9 below is
        // the one exception — data-only, explained on its own comment.)
        //
        // std::vector rather than a constexpr std::array: SchemaMigration
        // holds a std::function, whose default constructor MSVC's STL
        // doesn't mark constexpr — an empty constexpr std::array<T, 0>
        // still instantiates that constructor path and fails to compile.
        const std::vector<SchemaMigration> kMigrations{
            // v1 -> v2: adds symbol_current.entity_id (decl/def
            // unification, folded into the same migration as selectivity
            // rather than a separate schema bump). Only the column is added
            // here; populating it is SymbolStore's resolve_entity_ids,
            // idempotent and re-run on demand (currently: after every
            // index_directory completes) rather than done once during
            // migration, since it depends on qualified_name-matching logic
            // that has nothing to do with schema shape and may need to
            // change independently of it.
            SchemaMigration{
                2,
                [](Database& conn) -> std::expected<void, Error> { return conn.execute("ALTER TABLE symbol_current ADD COLUMN entity_id TEXT;"); },
            },
            // v2 -> v3: the workspace schema (`workspace`,
            // `principal`, `workspace_member`) plus `memory`'s new scoping/
            // authorship/visibility columns and `repo.workspace_id`, all in
            // this same migration. Landing
            // together because `workspace`/`principal` didn't exist before
            // this migration, so there's no earlier point any of the other
            // columns' REFERENCES clauses could have targeted.
            //
            // `workspace_member.role` is a role, not a boolean `can_write`:
            // a member such as an intern needs to use the tools without
            // having full run of the data, and a two-state boolean
            // can't express "can read/write but not delete."
            // `principal.is_admin` is a separate concern: a global
            // "can administer the server" flag, orthogonal to per-workspace
            // `role` (a principal can be
            // `maintainer` of one workspace and `is_admin = 0` the entire
            // time — two axes, not one hierarchy).
            SchemaMigration{
                3,
                [](Database& conn) -> std::expected<void, Error> {
                    if (auto r = conn.execute(R"sql(
                        CREATE TABLE workspace (
                            workspace_id INTEGER PRIMARY KEY,
                            slug         TEXT NOT NULL UNIQUE,
                            label        TEXT
                        );

                        CREATE TABLE principal (
                            principal_id INTEGER PRIMARY KEY,
                            slug         TEXT NOT NULL UNIQUE,
                            label        TEXT,
                            token_sha256 TEXT NOT NULL UNIQUE,
                            is_admin     INTEGER NOT NULL DEFAULT 0,
                            created_at   TEXT,
                            revoked_at   TEXT
                        );

                        CREATE TABLE workspace_member (
                            workspace_id INTEGER NOT NULL REFERENCES workspace(workspace_id),
                            principal_id INTEGER NOT NULL REFERENCES principal(principal_id),
                            role         TEXT NOT NULL DEFAULT 'contributor' CHECK(role IN ('viewer', 'contributor', 'maintainer')),
                            PRIMARY KEY(workspace_id, principal_id)
                        );
                    )sql");
                        !r)
                    {
                        return r;
                    }
                    if (auto r = conn.execute("ALTER TABLE repo ADD COLUMN workspace_id INTEGER REFERENCES workspace(workspace_id);"); !r)
                    {
                        return r;
                    }
                    if (auto r = conn.execute("ALTER TABLE memory ADD COLUMN repo_id INTEGER REFERENCES repo(repo_id);"); !r)
                    {
                        return r;
                    }
                    if (auto r = conn.execute("ALTER TABLE memory ADD COLUMN workspace_id INTEGER REFERENCES workspace(workspace_id);"); !r)
                    {
                        return r;
                    }
                    if (auto r = conn.execute("ALTER TABLE memory ADD COLUMN author_id INTEGER REFERENCES principal(principal_id);"); !r)
                    {
                        return r;
                    }
                    // The default for existing rows: (repo_id=NULL, workspace_id=NULL, author_id=NULL) is the
                    // only non-lossy default, since nothing currently records
                    // which repo/workspace/author a pre-existing memory came
                    // from and guessing would be worse than admitting it.
                    // visibility='workspace' rather than 'private': these rows
                    // were written when there was one user and no privacy
                    // concept, so calling them private would be a false claim
                    // about intent, and it would hide the user's own
                    // existing data from the user's own new principal.
                    return conn.execute(
                        "ALTER TABLE memory ADD COLUMN visibility TEXT NOT NULL DEFAULT 'workspace' CHECK(visibility IN ('private', "
                        "'workspace'));");
                },
            },
            // v3 -> v4: call-site extraction and real graph edges.
            // edge_current.call_count is the weight column:
            // nullable, populated only for 'calls' edges once
            // resolve_call_edges lands. The unique index is what lets an
            // unresolved-'calls'-edge INSERT use ON CONFLICT(src_symbol_id,
            // dst_unresolved, kind) DO NOTHING without multiplying rows on
            // a re-index of unchanged content, whether or not that row has
            // since been resolved — see kSchemaDdl's own comment on the
            // same index for the full reasoning (a fresh database gets it
            // there; this is the same shape for an existing one).
            SchemaMigration{
                4,
                [](Database& conn) -> std::expected<void, Error> {
                    if (auto r = conn.execute("ALTER TABLE edge_current ADD COLUMN call_count INTEGER;"); !r)
                    {
                        return r;
                    }
                    return conn.execute("CREATE UNIQUE INDEX edge_call_dedup ON edge(src_symbol_id, dst_unresolved, kind);");
                },
            },
            // v4 -> v5: file_include — see kSchemaDdl's own
            // comment on this table for the full reasoning (a separate
            // table, not forced into the symbol_id-keyed edge/edge_current
            // shape, and CURRENT-only since include resolution is
            // deterministic, not ambiguous the way calls are).
            SchemaMigration{
                5,
                [](Database& conn) -> std::expected<void, Error> {
                    return conn.execute(R"sql(
                        CREATE TABLE file_include (
                            src_file_id  INTEGER NOT NULL REFERENCES file(file_id),
                            dst_file_id  INTEGER REFERENCES file(file_id),
                            include_text TEXT NOT NULL,
                            PRIMARY KEY(src_file_id, include_text)
                        );
                    )sql");
                },
            },
            // v5 -> v6: memory.kind gains 'session'. SQLite
            // cannot ALTER a CHECK constraint, so this is a table-rebuild:
            // create memory_new with the widened CHECK, copy every row
            // verbatim, drop the old table, rename the new one back to
            // "memory". Safe to do inside this migration's own transaction
            // WITHOUT touching PRAGMA foreign_keys (which can't be toggled
            // mid-transaction anyway — see ensure_schema's unconditional
            // `PRAGMA foreign_keys=ON` before apply_migrations ever runs):
            // DROP TABLE is exempt from FK action processing in SQLite
            // (verified against SQLite's own foreign-key docs — FK actions
            // only fire on DELETE/UPDATE against a parent row, never on
            // DROP TABLE or ALTER TABLE), and no DML runs against
            // memory_link during this migration at all. memory_link's own
            // `REFERENCES memory(memory_id)` and this table's own
            // self-referencing `superseded_by REFERENCES memory(memory_id)`
            // both resolve correctly once memory_new is renamed back to
            // the exact original name "memory" — no FK text ever needs
            // rewriting since the name never actually changes end to end.
            // No triggers/indexes on `memory` itself to recreate (memory_fts
            // is a standalone FTS5 table populated at insert time, not
            // trigger-synced — see kSchemaDdl's own comment on symbol_fts
            // for why that pattern was chosen).
            SchemaMigration{
                6,
                [](Database& conn) -> std::expected<void, Error> {
                    return conn.execute(R"sql(
                        CREATE TABLE memory_new (
                            memory_id     TEXT PRIMARY KEY,
                            kind          TEXT NOT NULL CHECK(kind IN ('fact','decision','lesson','preference','session')),
                            scope         TEXT,
                            title         TEXT NOT NULL,
                            body          TEXT NOT NULL,
                            created_at    TEXT,
                            source        TEXT,
                            superseded_by TEXT REFERENCES memory(memory_id),
                            repo_id       INTEGER REFERENCES repo(repo_id),
                            workspace_id  INTEGER REFERENCES workspace(workspace_id),
                            author_id     INTEGER REFERENCES principal(principal_id),
                            visibility    TEXT NOT NULL DEFAULT 'workspace' CHECK(visibility IN ('private', 'workspace'))
                        );
                        INSERT INTO memory_new SELECT * FROM memory;
                        DROP TABLE memory;
                        ALTER TABLE memory_new RENAME TO memory;
                    )sql");
                },
            },
            // v6 -> v7: see
            // kSchemaDdl's own comment on this table for the full
            // reasoning (hook-serving state, not a memory).
            SchemaMigration{
                7,
                [](Database& conn) -> std::expected<void, Error> {
                    return conn.execute(R"sql(
                        CREATE TABLE digest_served (
                            session_id TEXT PRIMARY KEY,
                            served_at  TEXT
                        );
                    )sql");
                },
            },
            // v7 -> v8: nudge's own per-category throttle table — see
            // kSchemaDdl's own comment on why this isn't just another row
            // shape in digest_served.
            SchemaMigration{
                8,
                [](Database& conn) -> std::expected<void, Error> {
                    return conn.execute(R"sql(
                        CREATE TABLE nudge_served (
                            session_id TEXT NOT NULL,
                            category   TEXT NOT NULL,
                            served_at  TEXT,
                            PRIMARY KEY(session_id, category)
                        );
                    )sql");
                },
            },
            // v8 -> v9: see migrate_v9_normalize_paths'
            // own header comment above for the full reasoning.
            SchemaMigration{
                9,
                [](Database& conn) -> std::expected<void, Error> { return migrate_v9_normalize_paths(conn); },
            },
            // v9 -> v10: see migrate_v10_backfill_file_lines'
            // own header comment above for the full reasoning.
            SchemaMigration{
                10,
                [](Database& conn) -> std::expected<void, Error> { return migrate_v10_backfill_file_lines(conn); },
            },
            // v10 -> v11: memory.importance. Plain ADD COLUMN
            // (SQLite allows CHECK on ADD COLUMN; every existing row takes
            // the DEFAULT, which satisfies it) — the backfill IS the
            // default: every pre-existing memory becomes 1 (normal), so
            // nothing is left unranked. See kSchemaDdl's memory table for
            // the enum meaning and the column-order note.
            SchemaMigration{
                11,
                [](Database& conn) -> std::expected<void, Error> {
                    return conn.execute(R"sql(
                        ALTER TABLE memory ADD COLUMN importance INTEGER NOT NULL DEFAULT 1 CHECK(importance BETWEEN 0 AND 3);
                    )sql");
                },
            },
            // v11 -> v12: recall's served-memory ledger. See
            // kSchemaDdl's own comment on why this is a separate table
            // from digest_served.
            SchemaMigration{
                12,
                [](Database& conn) -> std::expected<void, Error> {
                    return conn.execute(R"sql(
                        CREATE TABLE memory_served (
                            session_id TEXT NOT NULL,
                            memory_id  TEXT NOT NULL,
                            served_by  TEXT NOT NULL CHECK(served_by IN ('digest','recall')),
                            served_at  TEXT,
                            PRIMARY KEY(session_id, memory_id)
                        );
                    )sql");
                },
            },
            // v12 -> v13: symbol_fts gains a `body` column
            // (markdown-only). FTS5 has no
            // ALTER TABLE ADD COLUMN, so this is the same table-rebuild
            // shape v5->v6 used for `memory` above: create symbol_fts_new
            // with the widened column set, copy every existing row with an
            // empty `body` (nothing indexed as markdown yet — markdown
            // isn't a recognized language until this same release), drop
            // the old table, rename back. No FK/trigger concerns at all
            // here (symbol_fts is a standalone FTS5 table, never
            // trigger-synced, nothing references it by foreign key) —
            // simpler than the memory rebuild in every way but the column
            // list itself.
            SchemaMigration{
                13,
                [](Database& conn) -> std::expected<void, Error> {
                    return conn.execute(R"sql(
                        CREATE VIRTUAL TABLE symbol_fts_new USING fts5(
                            symbol_id UNINDEXED,
                            name,
                            qualified_name,
                            signature,
                            body
                        );
                        INSERT INTO symbol_fts_new (symbol_id, name, qualified_name, signature, body)
                            SELECT symbol_id, name, qualified_name, signature, '' FROM symbol_fts;
                        DROP TABLE symbol_fts;
                        ALTER TABLE symbol_fts_new RENAME TO symbol_fts;
                    )sql");
                },
            },
            // v13 -> v14: file_state gains the stat
            // columns that make a staleness *check* cost a directory walk
            // instead of a full content read per file.
            // Existing rows keep NULL: "unknown, hash to decide" is the
            // only honest backfill — nothing recorded what the disk said
            // when those rows were written.
            SchemaMigration{
                14,
                [](Database& conn) -> std::expected<void, Error> {
                    if (auto r = conn.execute("ALTER TABLE file_state ADD COLUMN mtime INTEGER;"); !r)
                    {
                        return r;
                    }
                    return conn.execute("ALTER TABLE file_state ADD COLUMN size INTEGER;");
                },
            },
            // v14 -> v15: the per-prompt staleness
            // notice's count guard (see kSchemaDdl's own comment on this
            // table). Nothing to backfill: an absent row already means
            // "never told," which is correct for every existing session.
            SchemaMigration{
                15,
                [](Database& conn) -> std::expected<void, Error> {
                    return conn.execute(R"sql(
                        CREATE TABLE stale_notice_served (
                            session_id  TEXT PRIMARY KEY,
                            stale_count INTEGER NOT NULL,
                            served_at   TEXT
                        );
                    )sql");
                },
            },
            // v15 -> v16: the mark-dirty set (see
            // kSchemaDdl's own comment on dirty_path). Nothing to
            // backfill: an empty set is the correct starting state.
            SchemaMigration{
                16,
                [](Database& conn) -> std::expected<void, Error> {
                    return conn.execute(R"sql(
                        CREATE TABLE dirty_path (
                            repo_id   INTEGER NOT NULL REFERENCES repo(repo_id),
                            path      TEXT NOT NULL,
                            marked_at TEXT,
                            PRIMARY KEY(repo_id, path)
                        );
                    )sql");
                },
            },
            // v16 -> v17: the per-repo auto-repair toggle
            // (see kSchemaDdl's own comment on repo.auto_repair). DEFAULT
            // 0 is the backfill: existing repos stay agent-driven until
            // someone flips them.
            SchemaMigration{
                17,
                [](Database& conn) -> std::expected<void, Error> {
                    return conn.execute("ALTER TABLE repo ADD COLUMN auto_repair INTEGER NOT NULL DEFAULT 0;");
                },
            },
            // v17 -> v18: work tracking (plan, task,
            // work_link, work_fts; see kSchemaDdl's own comments on each).
            // Nothing to backfill here: seeding plan rows from existing
            // plan docs is a one-time, tool-driven import, deliberately NOT
            // a schema migration — it reads the vault, and migrations must
            // never depend on files outside the database.
            SchemaMigration{
                18,
                [](Database& conn) -> std::expected<void, Error> {
                    return conn.execute(R"sql(
                        CREATE TABLE plan (
                            plan_id       TEXT PRIMARY KEY,
                            workspace_id  INTEGER NOT NULL REFERENCES workspace(workspace_id),
                            repo_id       INTEGER REFERENCES repo(repo_id),
                            title         TEXT NOT NULL,
                            summary       TEXT,
                            status        TEXT NOT NULL CHECK(status IN ('draft','active','done','superseded','abandoned')),
                            superseded_by TEXT REFERENCES plan(plan_id),
                            doc_path      TEXT,
                            author_id     INTEGER REFERENCES principal(principal_id),
                            created_at    TEXT,
                            updated_at    TEXT
                        );

                        CREATE TABLE task (
                            task_id      TEXT PRIMARY KEY,
                            plan_id      TEXT REFERENCES plan(plan_id),
                            workspace_id INTEGER NOT NULL REFERENCES workspace(workspace_id),
                            repo_id      INTEGER REFERENCES repo(repo_id),
                            title        TEXT NOT NULL,
                            body         TEXT,
                            status       TEXT NOT NULL CHECK(status IN ('pending','in_progress','blocked','done','cancelled')),
                            priority     INTEGER NOT NULL DEFAULT 1 CHECK(priority BETWEEN 0 AND 3),
                            ordinal      INTEGER,
                            author_id    INTEGER REFERENCES principal(principal_id),
                            created_at   TEXT,
                            updated_at   TEXT,
                            closed_at    TEXT,
                            close_note   TEXT
                        );

                        CREATE TABLE work_link (
                            owner_kind  TEXT NOT NULL CHECK(owner_kind IN ('plan','task')),
                            owner_id    TEXT NOT NULL,
                            target_kind TEXT NOT NULL,
                            target_id   TEXT NOT NULL,
                            relation    TEXT NOT NULL,
                            PRIMARY KEY(owner_kind, owner_id, target_kind, target_id, relation)
                        );

                        CREATE VIRTUAL TABLE work_fts USING fts5(
                            owner_kind UNINDEXED,
                            owner_id UNINDEXED,
                            title,
                            body
                        );
                    )sql");
                },
            },
            // v18 -> v19: file_blob_history (see
            // kSchemaDdl's own comment). The seed INSERT records what the
            // database already KNOWS — every file's current (file_id,
            // blob_id) pair, observed_at = its real indexed_at — so an
            // upgraded install's history starts coherent instead of
            // empty. OLD versions are deliberately NOT fabricated here:
            // they surface through the honest `derived` path instead
            // (the no-faked-precision rule).
            SchemaMigration{
                19,
                [](Database& conn) -> std::expected<void, Error> {
                    return conn.execute(R"sql(
                        CREATE TABLE file_blob_history (
                            file_id     INTEGER NOT NULL REFERENCES file(file_id),
                            blob_id     TEXT NOT NULL REFERENCES blob(blob_id),
                            observed_at TEXT,
                            PRIMARY KEY(file_id, blob_id)
                        );
                        INSERT INTO file_blob_history (file_id, blob_id, observed_at)
                            SELECT file_id, blob_id, indexed_at FROM file_state WHERE blob_id IS NOT NULL;
                    )sql");
                },
            },
            // v19 -> v20: repo.local_root (see kSchemaDdl's own
            // comment). NULL is the honest backfill: nothing recorded
            // where a repo's files lived, and the decision is a
            // dev-phase wipe + fresh index rather than guessing a root
            // out of the old absolute rows.
            SchemaMigration{
                20,
                [](Database& conn) -> std::expected<void, Error> {
                    return conn.execute("ALTER TABLE repo ADD COLUMN local_root TEXT;");
                },
            },
            // v20 -> v21: one migration, goal + question tables and
            // plan's goal_id/importance columns per kSchemaDdl's own
            // comments. work_link is REBUILT, not ALTERed — its
            // owner_kind CHECK must admit 'question', and SQLite CHECKs
            // are immutable; nothing references
            // work_link by FK, so the rebuild is create/copy/drop/rename,
            // no repointing. Nothing to backfill: importance's DEFAULT 1
            // is the honest normal, goal membership starts explicit.
            SchemaMigration{
                21,
                [](Database& conn) -> std::expected<void, Error> {
                    return conn.execute(R"sql(
                        CREATE TABLE goal (
                            goal_id      TEXT PRIMARY KEY,
                            workspace_id INTEGER NOT NULL REFERENCES workspace(workspace_id),
                            title        TEXT NOT NULL,
                            summary      TEXT,
                            status       TEXT NOT NULL CHECK(status IN ('planned','current','reached','dropped')),
                            ordinal      INTEGER,
                            author_id    INTEGER REFERENCES principal(principal_id),
                            created_at   TEXT,
                            updated_at   TEXT,
                            closed_at    TEXT,
                            close_note   TEXT
                        );

                        CREATE TABLE question (
                            question_id   TEXT PRIMARY KEY,
                            plan_id       TEXT REFERENCES plan(plan_id),
                            workspace_id  INTEGER NOT NULL REFERENCES workspace(workspace_id),
                            repo_id       INTEGER REFERENCES repo(repo_id),
                            title         TEXT NOT NULL,
                            body          TEXT,
                            options_json  TEXT,
                            anchor        TEXT,
                            status        TEXT NOT NULL CHECK(status IN ('open','answered','withdrawn')),
                            priority      INTEGER NOT NULL DEFAULT 1 CHECK(priority BETWEEN 0 AND 3),
                            answer        TEXT,
                            chosen_option INTEGER,
                            answered_by   INTEGER REFERENCES principal(principal_id),
                            answered_at   TEXT,
                            ordinal       INTEGER,
                            author_id     INTEGER REFERENCES principal(principal_id),
                            created_at    TEXT,
                            updated_at    TEXT
                        );

                        ALTER TABLE plan ADD COLUMN goal_id TEXT REFERENCES goal(goal_id);
                        ALTER TABLE plan ADD COLUMN importance INTEGER NOT NULL DEFAULT 1 CHECK(importance BETWEEN 0 AND 3);

                        CREATE TABLE work_link_v21 (
                            owner_kind  TEXT NOT NULL CHECK(owner_kind IN ('plan','task','question')),
                            owner_id    TEXT NOT NULL,
                            target_kind TEXT NOT NULL,
                            target_id   TEXT NOT NULL,
                            relation    TEXT NOT NULL,
                            PRIMARY KEY(owner_kind, owner_id, target_kind, target_id, relation)
                        );
                        INSERT INTO work_link_v21 SELECT owner_kind, owner_id, target_kind, target_id, relation FROM work_link;
                        DROP TABLE work_link;
                        ALTER TABLE work_link_v21 RENAME TO work_link;
                    )sql");
                },
            },
            // task-level goal ownership. task.goal_id is the
            // override column: unset falls back live
            // to the task's plan.goal_id, never copied at creation. A
            // sibling goal_stage table shipped in this same rung on the
            // day this migration was first written, off a
            // pre-reframe reading; it was killed the same day — stages are
            // SUBSUMED by task.goal_id across the
            // ordered goal ladder (a plan's tasks staged across goals ARE
            // its stages), not a stored row somebody must flip by hand.
            // Removed from this rung rather than added as a v23 DROP —
            // dev-phase, same-day, matching the edit-in-place
            // precedent; nothing ever referenced it.
            SchemaMigration{
                22,
                [](Database& conn) -> std::expected<void, Error> {
                    return conn.execute(R"sql(
                        ALTER TABLE task ADD COLUMN goal_id TEXT REFERENCES goal(goal_id);
                    )sql");
                },
            },
            // v22 -> v23: the proposed-answers extension.
            // question_proposal is a NEW table (see
            // kSchemaDdl's own comment), and question gains
            // accepted_proposal_id — an ALTER, not a rebuild, since it's a
            // plain nullable column with no CHECK to widen. Nothing to
            // backfill: every pre-existing question ruling stands as "no
            // proposal accepted," which is the honest truth (proposals
            // didn't exist yet).
            SchemaMigration{
                23,
                [](Database& conn) -> std::expected<void, Error> {
                    return conn.execute(R"sql(
                        CREATE TABLE question_proposal (
                            proposal_id  TEXT PRIMARY KEY,
                            question_id  TEXT NOT NULL REFERENCES question(question_id),
                            workspace_id INTEGER NOT NULL REFERENCES workspace(workspace_id),
                            body         TEXT NOT NULL,
                            author_id    INTEGER REFERENCES principal(principal_id),
                            created_at   TEXT
                        );
                        CREATE INDEX question_proposal_question_idx ON question_proposal(question_id);
                        ALTER TABLE question ADD COLUMN accepted_proposal_id TEXT REFERENCES question_proposal(proposal_id);
                    )sql");
                },
            },
            // v23 -> v24: the propose/accept model for plan/task/
            // question editability (see kSchemaDdl's own comment on
            // work_edit_history) — a NEW table, nothing to backfill (every
            // pre-existing row's content stands as "never edited," the
            // honest truth for rows written before this rung existed).
            SchemaMigration{
                24,
                [](Database& conn) -> std::expected<void, Error> {
                    return conn.execute(R"sql(
                        CREATE TABLE work_edit_history (
                            history_id  TEXT PRIMARY KEY,
                            entity_kind TEXT NOT NULL CHECK(entity_kind IN ('plan','task','question')),
                            entity_id   TEXT NOT NULL,
                            field_name  TEXT NOT NULL,
                            old_value   TEXT,
                            edited_by   INTEGER REFERENCES principal(principal_id),
                            edited_at   TEXT
                        );
                        CREATE INDEX work_edit_history_entity_idx ON work_edit_history(entity_kind, entity_id, edited_at);
                    )sql");
                },
            },
            // v24 -> v25: the
            // Journal (see kSchemaDdl's own comment on `journal`/
            // `journal_entry` for the full reasoning). A NEW pair of
            // tables, nothing to backfill — journal didn't exist before
            // this rung, so there is no prior data to reinterpret.
            SchemaMigration{
                25,
                [](Database& conn) -> std::expected<void, Error> {
                    return conn.execute(R"sql(
                        CREATE TABLE journal (
                            journal_id   TEXT PRIMARY KEY,
                            workspace_id INTEGER NOT NULL REFERENCES workspace(workspace_id),
                            title        TEXT NOT NULL,
                            author_id    INTEGER REFERENCES principal(principal_id),
                            created_at   TEXT
                        );

                        CREATE TABLE journal_entry (
                            entry_id    TEXT PRIMARY KEY,
                            journal_id  TEXT NOT NULL REFERENCES journal(journal_id),
                            body        TEXT NOT NULL,
                            created_at  TEXT,
                            author_id   INTEGER REFERENCES principal(principal_id)
                        );

                        CREATE INDEX journal_entry_journal_idx ON journal_entry(journal_id, created_at);
                    )sql");
                },
            },
            // v25 -> v26: goal_stage arrives, plan and task
            // both gain the stage_id override column (see kSchemaDdl's own
            // comments on `goal_stage`/plan.stage_id/task.stage_id for the
            // full reasoning, including why this is NOT the same mistake
            // as the same-day-removed v22 goal_stage table). Nothing to
            // backfill — none of these three things existed before this
            // rung, so there is no prior data to reinterpret.
            //
            // IF NOT EXISTS on goal_stage specifically: the earlier v22 attempt
            // was reverted by editing
            // kSchemaDdl/that rung in place, not by dropping the table from
            // any database that had already run it. A database that ran
            // the original v22 still carries an empty, unreferenced
            // goal_stage table with this identical column shape, which
            // this migration would otherwise collide with. Column shape is
            // byte-identical to the one below, so IF NOT EXISTS is safe —
            // no data to lose, nothing to reconcile.
            SchemaMigration{
                26,
                [](Database& conn) -> std::expected<void, Error> {
                    return conn.execute(R"sql(
                        CREATE TABLE IF NOT EXISTS goal_stage (
                            stage_id   TEXT PRIMARY KEY,
                            goal_id    TEXT NOT NULL REFERENCES goal(goal_id),
                            title      TEXT NOT NULL,
                            ordinal    INTEGER,
                            status     TEXT NOT NULL CHECK(status IN ('planned','current','reached','dropped')),
                            author_id  INTEGER REFERENCES principal(principal_id),
                            created_at TEXT,
                            updated_at TEXT,
                            closed_at  TEXT,
                            close_note TEXT
                        );
                        ALTER TABLE plan ADD COLUMN stage_id TEXT REFERENCES goal_stage(stage_id);
                        ALTER TABLE task ADD COLUMN stage_id TEXT REFERENCES goal_stage(stage_id);
                    )sql");
                },
            },
            // v26 -> v27: agent_session
            // arrives (see kSchemaDdl's own comment on this table for the
            // full identity-scheme reasoning). A NEW table, nothing to
            // backfill — nothing spawned by Kaarne's own orchestrator
            // existed before this rung, and memory.kind='session' rows
            // (the OLD, still-live hook-captured-external half) are a
            // deliberately separate table this migration never touches.
            SchemaMigration{
                27,
                [](Database& conn) -> std::expected<void, Error> {
                    return conn.execute(R"sql(
                        CREATE TABLE agent_session (
                            session_id          TEXT PRIMARY KEY,
                            workspace_id        INTEGER NOT NULL REFERENCES workspace(workspace_id),
                            repo_id             INTEGER REFERENCES repo(repo_id),
                            external_session_id TEXT,
                            harness             TEXT,
                            runner              TEXT,
                            status              TEXT NOT NULL CHECK(status IN ('running', 'exited', 'killed')),
                            title               TEXT,
                            author_id           INTEGER REFERENCES principal(principal_id),
                            created_at          TEXT,
                            updated_at          TEXT,
                            closed_at           TEXT,
                            exit_code           INTEGER
                        );
                        CREATE INDEX agent_session_workspace_idx ON agent_session(workspace_id, updated_at);
                        CREATE INDEX agent_session_external_idx ON agent_session(external_session_id);
                    )sql");
                },
            },
            // v27 -> v28: agent_transcript_event (see kSchemaDdl's own comment on this
            // table for the full reasoning). A NEW table, nothing to
            // backfill — no AgentProcess/AgentSessionRegistry existed
            // before this rung, so there is no prior output to reinterpret.
            SchemaMigration{
                28,
                [](Database& conn) -> std::expected<void, Error> {
                    return conn.execute(R"sql(
                        CREATE TABLE agent_transcript_event (
                            event_id   INTEGER PRIMARY KEY,
                            session_id TEXT NOT NULL,
                            body       BLOB NOT NULL,
                            created_at TEXT
                        );
                        CREATE INDEX agent_transcript_event_session_idx ON agent_transcript_event(session_id, event_id);
                    )sql");
                },
            },
            // v28 -> v29: `provider`/`role_default` arrive (see kSchemaDdl's own
            // comment on both tables for the full reasoning: no secrets
            // here, ever — see Providers/LocalSecretStore.hpp for where a
            // token actually lives). Two NEW tables, nothing to backfill —
            // the AI Core surface (Providers/AiConfig.hpp) has been
            // env-var-only up to this rung, so there is no prior
            // provider/role-routing data anywhere to migrate forward.
            SchemaMigration{
                29,
                [](Database& conn) -> std::expected<void, Error> {
                    return conn.execute(R"sql(
                        CREATE TABLE provider (
                            provider_id         TEXT PRIMARY KEY,
                            workspace_id        INTEGER NOT NULL REFERENCES workspace(workspace_id),
                            kind                TEXT NOT NULL CHECK(kind IN ('harness', 'model_endpoint')),
                            backend             TEXT NOT NULL,
                            label               TEXT NOT NULL,
                            base_url            TEXT,
                            command             TEXT,
                            default_model       TEXT,
                            allow_remote        INTEGER NOT NULL DEFAULT 0,
                            last_probe_at       TEXT,
                            last_probe_ok       INTEGER,
                            last_probe_message  TEXT,
                            last_probe_models   TEXT,
                            author_id           INTEGER REFERENCES principal(principal_id),
                            created_at          TEXT,
                            updated_at          TEXT
                        );
                        CREATE INDEX provider_workspace_idx ON provider(workspace_id);
                        CREATE TABLE role_default (
                            workspace_id     INTEGER NOT NULL REFERENCES workspace(workspace_id),
                            role             TEXT NOT NULL,
                            provider_id      TEXT REFERENCES provider(provider_id) ON DELETE SET NULL,
                            model            TEXT,
                            effort           TEXT,
                            permission_mode  TEXT,
                            author_id        INTEGER REFERENCES principal(principal_id),
                            updated_at       TEXT,
                            PRIMARY KEY (workspace_id, role)
                        );
                    )sql");
                },
            },
            // v29 -> v30: a session's
            // launch settings (model/permission-mode/effort, the flags
            // actually passed to build_claude_command_line at spawn) were
            // never recorded anywhere, so the composer had no way to show
            // what a session was actually running with; the user had to
            // remember and re-pick them every time, and the picker's
            // selections after launch were silently meaningless. Plain
            // ALTERs, nothing to backfill — existing rows honestly have
            // NULL (their settings genuinely weren't recorded at launch).
            SchemaMigration{
                30,
                [](Database& conn) -> std::expected<void, Error> {
                    return conn.execute(R"sql(
                        ALTER TABLE agent_session ADD COLUMN model TEXT;
                        ALTER TABLE agent_session ADD COLUMN permission_mode TEXT;
                        ALTER TABLE agent_session ADD COLUMN effort TEXT;
                    )sql");
                },
            },
            // v30 -> v31: resume needs the ORIGINAL launch's
            // working directory to respawn into the same place; repo_id
            // alone can't reconstruct an explicit-workingDir launch (one
            // with no repo at all). Plain ALTER, nothing to backfill —
            // existing rows honestly have NULL (recorded from the next
            // launch onward, same discipline as v30's own settings columns).
            SchemaMigration{
                31,
                [](Database& conn) -> std::expected<void, Error> {
                    return conn.execute("ALTER TABLE agent_session ADD COLUMN working_dir TEXT;");
                },
            },
            // v31 -> v32: the shared-DB bus
            // a permission_prompt tool call and the dashboard's
            // approve/deny answer route both need. See kSchemaDdl's own
            // copy of this table (above) for the full reasoning; identical
            // DDL, just reached via the migration path for an existing DB
            // instead of the fresh-database path.
            SchemaMigration{
                32,
                [](Database& conn) -> std::expected<void, Error> {
                    return conn.execute(R"sql(
                        CREATE TABLE agent_permission_request (
                            request_id  TEXT PRIMARY KEY,
                            session_id  TEXT NOT NULL,
                            tool_name   TEXT NOT NULL,
                            tool_input  TEXT NOT NULL,
                            tool_use_id TEXT NOT NULL,
                            status      TEXT NOT NULL DEFAULT 'pending' CHECK(status IN ('pending', 'allow', 'deny')),
                            message     TEXT,
                            created_at  TEXT,
                            decided_at  TEXT
                        );
                        CREATE INDEX agent_permission_request_session_idx ON agent_permission_request(session_id, created_at);
                    )sql");
                },
            },
            // v32 -> v33: a general `reason`
            // column on work_edit_history, not a goal_id-only special
            // case (see kSchemaDdl's own comment on this table for the
            // full reasoning). Plain ALTER, nothing to backfill — every
            // row written before this migration honestly has NULL (no
            // caller collected a reason before there was a way to ask for
            // one).
            SchemaMigration{
                33,
                [](Database& conn) -> std::expected<void, Error> {
                    return conn.execute("ALTER TABLE work_edit_history ADD COLUMN reason TEXT;");
                },
            },
            // v33 -> v34: the workspace_link
            // table, see kSchemaDdl's own comment on it for the full shape
            // reasoning. New table, nothing to backfill.
            SchemaMigration{
                34,
                [](Database& conn) -> std::expected<void, Error> {
                    return conn.execute(R"sql(
                        CREATE TABLE workspace_link (
                            from_workspace_id INTEGER NOT NULL REFERENCES workspace(workspace_id),
                            to_workspace_id   INTEGER NOT NULL REFERENCES workspace(workspace_id),
                            created_by        INTEGER REFERENCES principal(principal_id),
                            created_at        TEXT,
                            PRIMARY KEY(from_workspace_id, to_workspace_id),
                            CHECK(from_workspace_id != to_workspace_id)
                        );
                    )sql");
                },
            },
            // v34 -> v35: the provider_preset table, see kSchemaDdl's own
            // comment on it for the full shape reasoning. New table,
            // nothing to backfill.
            SchemaMigration{
                35,
                [](Database& conn) -> std::expected<void, Error> {
                    return conn.execute(R"sql(
                        CREATE TABLE provider_preset (
                            preset_id        TEXT PRIMARY KEY,
                            provider_id      TEXT NOT NULL REFERENCES provider(provider_id) ON DELETE CASCADE,
                            label            TEXT NOT NULL,
                            model            TEXT,
                            effort           TEXT,
                            permission_mode  TEXT,
                            author_id        INTEGER REFERENCES principal(principal_id),
                            created_at       TEXT,
                            updated_at       TEXT,
                            UNIQUE(provider_id, label)
                        );
                        CREATE INDEX provider_preset_provider_idx ON provider_preset(provider_id);
                    )sql");
                },
            },
            // v35 -> v36: see kSchemaDdl's
            // own comment on `provider.system_prompt` for the full
            // reasoning. NULL for every existing row (the harness's own
            // default keeps applying, byte-for-byte, until someone
            // deliberately sets one) -- nothing to backfill.
            SchemaMigration{
                36,
                [](Database& conn) -> std::expected<void, Error> {
                    return conn.execute("ALTER TABLE provider ADD COLUMN system_prompt TEXT;");
                },
            },
            // v36 -> v37: see
            // kSchemaDdl's own comment on `agent_session.provider_id` for
            // the full reasoning (the session-lifetime endpoint+harness
            // lock; respawn paths reapply it). NULL for every existing row
            // (they were launched before any binding existed -- resume
            // keeps its current ambient behavior for them, honestly), so
            // nothing to backfill.
            SchemaMigration{
                37,
                [](Database& conn) -> std::expected<void, Error> {
                    return conn.execute("ALTER TABLE agent_session ADD COLUMN provider_id TEXT;");
                },
            },
            // v37 -> v38: `endpoint` supersedes `provider`. See kSchemaDdl's own
            // comment on `endpoint` for the full four-layer reasoning;
            // this migration just gets existing rows there losslessly.
            // Existing rows carried a conflated kind IN ('harness',
            // 'model_endpoint') + free `backend` string; the new `kind`
            // enum is harness-agnostic (WHERE a model is served, not HOW a
            // CLI is invoked), so the mapping is mechanical: backend =
            // 'ollama' becomes kind = 'ollama' regardless of the old kind
            // (both an Ollama-backed harness row and an Ollama
            // model_endpoint row describe the same real endpoint); a
            // base_url set on anything else means a gateway (kind =
            // 'openai_gateway'); no base_url means the ambient Claude
            // subscription login (kind = 'anthropic_subscription' -- the
            // 'anthropic_api' case, an explicit API key with no base_url
            // override, has no signal to distinguish it in the old schema
            // and is left for a human to reclassify via Settings if it
            // ever applies). `command`/`backend` (the old harness-shaped
            // columns) are dropped -- the harness itself is an in-code
            // registry now, not data. `credential_ref` defaults to
            // 'inline' wherever a base_url was set (matching today's
            // ACTUAL runtime behavior -- ApiRoutes.cpp's respawn path
            // already checks LocalSecretStore unconditionally for any
            // base_url'd provider) and empty otherwise; `extra_env` starts
            // NULL, nothing maps to it yet. Table rebuilds throughout (not
            // simple ALTERs): SQLite can't widen a CHECK constraint or
            // repoint a FK target in place, and DROP TABLE is exempt from
            // FK action processing (verified against SQLite's own docs --
            // see the v6 memory-table-rebuild migration's own comment), so
            // dropping `provider`/`provider_preset`/the old `role_default`
            // after their data is copied out is safe regardless of
            // statement order relative to PRAGMA foreign_keys=ON.
            SchemaMigration{
                38,
                [](Database& conn) -> std::expected<void, Error> {
                    return conn.execute(R"sql(
                        CREATE TABLE endpoint (
                            endpoint_id         TEXT PRIMARY KEY,
                            kind                TEXT NOT NULL CHECK(kind IN ('anthropic_subscription', 'anthropic_api', 'openai_gateway', 'ollama')),
                            label               TEXT NOT NULL,
                            base_url            TEXT,
                            credential_ref      TEXT,
                            default_model       TEXT,
                            system_prompt       TEXT,
                            extra_env           TEXT,
                            allow_remote        INTEGER NOT NULL DEFAULT 0,
                            last_probe_at       TEXT,
                            last_probe_ok       INTEGER,
                            last_probe_message  TEXT,
                            last_probe_models   TEXT,
                            author_id           INTEGER REFERENCES principal(principal_id),
                            created_at          TEXT,
                            updated_at          TEXT
                        );
                        INSERT INTO endpoint (endpoint_id, kind, label, base_url, credential_ref, default_model,
                                               system_prompt, extra_env, allow_remote, last_probe_at, last_probe_ok,
                                               last_probe_message, last_probe_models, author_id, created_at, updated_at)
                        SELECT
                            provider_id,
                            CASE
                                WHEN backend = 'ollama' THEN 'ollama'
                                WHEN base_url IS NOT NULL AND base_url != '' THEN 'openai_gateway'
                                ELSE 'anthropic_subscription'
                            END,
                            label, base_url,
                            CASE WHEN base_url IS NOT NULL AND base_url != '' THEN 'inline' ELSE '' END,
                            default_model, system_prompt, NULL, allow_remote, last_probe_at, last_probe_ok,
                            last_probe_message, last_probe_models, author_id, created_at, updated_at
                        FROM provider;

                        CREATE TABLE endpoint_preset (
                            preset_id        TEXT PRIMARY KEY,
                            endpoint_id      TEXT NOT NULL REFERENCES endpoint(endpoint_id) ON DELETE CASCADE,
                            label            TEXT NOT NULL,
                            model            TEXT,
                            effort           TEXT,
                            permission_mode  TEXT,
                            author_id        INTEGER REFERENCES principal(principal_id),
                            created_at       TEXT,
                            updated_at       TEXT,
                            UNIQUE(endpoint_id, label)
                        );
                        INSERT INTO endpoint_preset (preset_id, endpoint_id, label, model, effort, permission_mode,
                                                      author_id, created_at, updated_at)
                        SELECT preset_id, provider_id, label, model, effort, permission_mode, author_id, created_at, updated_at
                        FROM provider_preset;
                        CREATE INDEX endpoint_preset_endpoint_idx ON endpoint_preset(endpoint_id);

                        ALTER TABLE role_default RENAME TO role_default_old;
                        CREATE TABLE role_default (
                            workspace_id     INTEGER NOT NULL REFERENCES workspace(workspace_id),
                            role             TEXT NOT NULL,
                            endpoint_id      TEXT REFERENCES endpoint(endpoint_id) ON DELETE SET NULL,
                            model            TEXT,
                            effort           TEXT,
                            permission_mode  TEXT,
                            author_id        INTEGER REFERENCES principal(principal_id),
                            updated_at       TEXT,
                            PRIMARY KEY (workspace_id, role)
                        );
                        INSERT INTO role_default (workspace_id, role, endpoint_id, model, effort, permission_mode, author_id, updated_at)
                        SELECT workspace_id, role, provider_id, model, effort, permission_mode, author_id, updated_at
                        FROM role_default_old;
                        DROP TABLE role_default_old;

                        DROP TABLE provider_preset;
                        DROP TABLE provider;

                        ALTER TABLE agent_session RENAME COLUMN provider_id TO endpoint_id;
                    )sql");
                },
            },
            // v39: the Four Layers consensus
            // -- endpoint slims to a pure target. v38's `kind` forked on
            // the wrong axis (anthropic_subscription vs anthropic_api is
            // the same kind of target, different auth); auth moves to the
            // harness's own auth modes and a real
            // credential table, never the
            // endpoint. `kind` and `credential_ref` retire; `protocols`
            // becomes a real list (endpoint_protocol) and `can_agent`/
            // `can_raw` capability flags arrive. Mechanical, mostly
            // lossless mapping from v38's kind: ollama speaks all three
            // protocols; anthropic_api speaks anthropic-messages;
            // openai_gateway speaks openai-chat. anthropic_subscription
            // rows DISSOLVE entirely -- a subscription is
            // an ambient auth mode of the claude_code harness with no
            // endpoint row at all, not a target with an empty base_url.
            //
            // Dissolving is a real deletion, not a rename, so every
            // reference to a dissolving endpoint_id needs explicit
            // cleanup BEFORE the table rebuild -- DROP TABLE bypasses FK
            // cascade actions entirely (the same lesson v38's own
            // migration comment already recorded), so role_default's own
            // ON DELETE SET NULL would silently never fire here if relied
            // on. role_default(session_default) and a running
            // agent_session can both be bound to the
            // anthropic_subscription row -- clearing their endpoint_id to empty/NULL is
            // exactly correct, not a data-loss shortcut: "no endpoint
            // bound" already means "ambient default" to both
            // RoleProviderResolver and the session-launch path, which is
            // precisely what an ambient-subscription auth mode is.
            // endpoint_preset rows on a dissolving endpoint are deleted
            // outright for the same reason (an orphaned preset pointing at
            // a now-nonexistent endpoint_id would be a silent zombie
            // forever otherwise).
            //
            // The rebuilt `endpoint` table keeps its OWN NAME throughout
            // (create endpoint_new, copy, drop endpoint, rename back) --
            // the same trick the v6 memory-table-rebuild migration used --
            // so role_default's and endpoint_preset's EXISTING
            // `REFERENCES endpoint(endpoint_id)` FK text stays valid with
            // no changes to either child table at all; only the parent's
            // shape changes. can_agent/can_raw default to true for every
            // carried-forward row (capabilities exposed, never locked
            // behind the backend): v38 had no
            // concept of this distinction, so restricting either flag
            // during migration would be inventing a restriction nobody
            // asked for, not preserving one that existed.
            SchemaMigration{
                39,
                [](Database& conn) -> std::expected<void, Error> {
                    return conn.execute(R"sql(
                        UPDATE role_default SET endpoint_id = NULL, updated_at = datetime('now')
                        WHERE endpoint_id IN (SELECT endpoint_id FROM endpoint WHERE kind = 'anthropic_subscription');

                        UPDATE agent_session SET endpoint_id = ''
                        WHERE endpoint_id IN (SELECT endpoint_id FROM endpoint WHERE kind = 'anthropic_subscription');

                        DELETE FROM endpoint_preset
                        WHERE endpoint_id IN (SELECT endpoint_id FROM endpoint WHERE kind = 'anthropic_subscription');

                        CREATE TABLE endpoint_new (
                            endpoint_id         TEXT PRIMARY KEY,
                            label               TEXT NOT NULL,
                            base_url            TEXT,
                            default_model       TEXT,
                            system_prompt       TEXT,
                            extra_env           TEXT,
                            can_agent           INTEGER NOT NULL DEFAULT 1,
                            can_raw             INTEGER NOT NULL DEFAULT 1,
                            allow_remote        INTEGER NOT NULL DEFAULT 0,
                            last_probe_at       TEXT,
                            last_probe_ok       INTEGER,
                            last_probe_message  TEXT,
                            last_probe_models   TEXT,
                            author_id           INTEGER REFERENCES principal(principal_id),
                            created_at          TEXT,
                            updated_at          TEXT
                        );
                        INSERT INTO endpoint_new (endpoint_id, label, base_url, default_model, system_prompt, extra_env,
                                                   can_agent, can_raw, allow_remote, last_probe_at, last_probe_ok,
                                                   last_probe_message, last_probe_models, author_id, created_at, updated_at)
                        SELECT endpoint_id, label, base_url, default_model, system_prompt, extra_env,
                               1, 1, allow_remote, last_probe_at, last_probe_ok, last_probe_message, last_probe_models,
                               author_id, created_at, updated_at
                        FROM endpoint
                        WHERE kind != 'anthropic_subscription';

                        CREATE TABLE endpoint_protocol (
                            endpoint_id TEXT NOT NULL REFERENCES endpoint_new(endpoint_id) ON DELETE CASCADE,
                            protocol    TEXT NOT NULL CHECK(protocol IN ('anthropic-messages', 'openai-chat', 'ollama-native')),
                            PRIMARY KEY (endpoint_id, protocol)
                        );
                        INSERT INTO endpoint_protocol (endpoint_id, protocol)
                        SELECT endpoint_id, 'anthropic-messages' FROM endpoint WHERE kind = 'ollama'
                        UNION ALL
                        SELECT endpoint_id, 'openai-chat' FROM endpoint WHERE kind = 'ollama'
                        UNION ALL
                        SELECT endpoint_id, 'ollama-native' FROM endpoint WHERE kind = 'ollama'
                        UNION ALL
                        SELECT endpoint_id, 'anthropic-messages' FROM endpoint WHERE kind = 'anthropic_api'
                        UNION ALL
                        SELECT endpoint_id, 'openai-chat' FROM endpoint WHERE kind = 'openai_gateway';

                        DROP TABLE endpoint;
                        ALTER TABLE endpoint_new RENAME TO endpoint;
                    )sql");
                },
            },
            // v40: the credential table arrives -- see kSchemaDdl's own comment
            // on `credential` for the full custody-split reasoning. A NEW
            // table, nothing to backfill: v39's retired credential_ref
            // column was never load-bearing for resolve_endpoint_respawn
            // (it always checked LocalSecretStore by endpoint_id
            // regardless of that column's value), so there is nothing real
            // to migrate forward.
            SchemaMigration{
                40,
                [](Database& conn) -> std::expected<void, Error> {
                    return conn.execute(R"sql(
                        CREATE TABLE credential (
                            credential_id      TEXT PRIMARY KEY,
                            endpoint_id        TEXT NOT NULL REFERENCES endpoint(endpoint_id) ON DELETE CASCADE,
                            principal_id       INTEGER REFERENCES principal(principal_id),
                            storage_kind       TEXT NOT NULL CHECK(storage_kind IN ('server_held', 'machine_local')),
                            ref                TEXT,
                            label              TEXT NOT NULL,
                            server_runner_only INTEGER NOT NULL DEFAULT 0,
                            author_id          INTEGER REFERENCES principal(principal_id),
                            created_at         TEXT,
                            updated_at         TEXT
                        );
                        CREATE INDEX credential_endpoint_idx ON credential(endpoint_id);
                        CREATE INDEX credential_principal_idx ON credential(principal_id);
                    )sql");
                },
            },
            // agent_session gains
            // credential_id, the third session-lifetime lock alongside
            // endpoint_id -- see kSchemaDdl's own comment on the column
            // for the full reasoning. NULL for every existing row (they
            // predate any credential-table-aware launch) -- honest, not a
            // migration gap: resolve_endpoint_respawn's existing
            // ambient/endpoint-keyed-secret path keeps working unchanged
            // for a row with no credential_id, exactly as it did before
            // this column existed.
            SchemaMigration{
                41,
                [](Database& conn) -> std::expected<void, Error> {
                    return conn.execute("ALTER TABLE agent_session ADD COLUMN credential_id TEXT;");
                },
            },
            // principal_session_default
            // arrives -- see kSchemaDdl's own comment on the table for
            // the full reasoning. A NEW table, nothing to backfill: no
            // principal has a personal launch preference recorded
            // anywhere pre-v42, so every principal simply falls back to
            // the instance default (role_default's own 'session_default'
            // row) until they set one, exactly the resolution order the
            // task calls for.
            SchemaMigration{
                42,
                [](Database& conn) -> std::expected<void, Error> {
                    return conn.execute(R"sql(
                        CREATE TABLE principal_session_default (
                            principal_id     INTEGER PRIMARY KEY REFERENCES principal(principal_id) ON DELETE CASCADE,
                            endpoint_id      TEXT REFERENCES endpoint(endpoint_id) ON DELETE SET NULL,
                            credential_id    TEXT REFERENCES credential(credential_id) ON DELETE SET NULL,
                            model            TEXT,
                            effort           TEXT,
                            permission_mode  TEXT,
                            updated_at       TEXT
                        );
                    )sql");
                },
            },
            // closes the disclosed dimensions
            // gap -- see kSchemaDdl's own comment on endpoint.dimensions
            // for the full reasoning. Simple ADD COLUMN (no rebuild): NULL
            // for every existing row, honest since no endpoint pre-v43 had
            // a DB-recorded vector width at all -- resolve_embedding_role_
            // provider's own env-var fallback keeps every such row working
            // exactly as it did before this column existed.
            SchemaMigration{
                43,
                [](Database& conn) -> std::expected<void, Error> {
                    return conn.execute("ALTER TABLE endpoint ADD COLUMN dimensions INTEGER;");
                },
            },
            // The runner catalog arrives --
            // see kSchemaDdl's own comment on the `runner` table for the
            // full reasoning. A NEW table, nothing to backfill: no runner
            // has ever been a first-class row before this -- the server's
            // own seeded row is created lazily by ensure_server_runner on
            // next startup, not by this migration itself (keeping the
            // migration a pure schema change, no app-level seeding logic
            // duplicated into a migration step).
            SchemaMigration{
                44,
                [](Database& conn) -> std::expected<void, Error> {
                    return conn.execute(R"sql(
                        CREATE TABLE runner (
                            runner_id            TEXT PRIMARY KEY,
                            label                TEXT NOT NULL,
                            kind                 TEXT NOT NULL CHECK(kind IN ('server', 'client')),
                            machine_fingerprint  TEXT,
                            token_sha256         TEXT,
                            author_id            INTEGER REFERENCES principal(principal_id),
                            last_seen_at         TEXT,
                            registered_at        TEXT,
                            revoked_at           TEXT
                        );
                        CREATE UNIQUE INDEX runner_single_server_idx ON runner(kind) WHERE kind = 'server';
                    )sql");
                },
            },
            // The outbound command channel's
            // durable per-runner queue -- see kSchemaDdl's own comment on
            // `runner_command` for the full reasoning. A NEW table,
            // nothing to backfill -- no command has ever been queued for
            // any runner before this.
            SchemaMigration{
                45,
                [](Database& conn) -> std::expected<void, Error> {
                    return conn.execute(R"sql(
                        CREATE TABLE runner_command (
                            command_id    INTEGER PRIMARY KEY,
                            runner_id     TEXT NOT NULL REFERENCES runner(runner_id) ON DELETE CASCADE,
                            kind          TEXT NOT NULL CHECK(kind IN ('launch', 'followup', 'interrupt', 'cancel')),
                            payload       TEXT,
                            created_at    TEXT,
                            delivered_at  TEXT
                        );
                        CREATE INDEX runner_command_pending_idx ON runner_command(runner_id, delivered_at);
                    )sql");
                },
            },
            // quick-chat sessions gain their own tag,
            // separate from work_link provenance -- see kSchemaDdl's own
            // comment on agent_session.is_quick for why this isn't a
            // fourth owner_kind value. Backfill: every existing row is a
            // pre-quick-chat launch, so DEFAULT 0 on the ADD COLUMN is the
            // whole backfill -- nothing was ever quick before this rung.
            SchemaMigration{
                46,
                [](Database& conn) -> std::expected<void, Error> {
                    return conn.execute(
                        "ALTER TABLE agent_session ADD COLUMN is_quick INTEGER NOT NULL DEFAULT 0 "
                        "CHECK(is_quick IN (0, 1));");
                },
            },
            // v47 (doc "Unified Endpoint Identity, Auth
            // Modes and Credential Pools"): credential gains its pool
            // grouping column, plus the two new tables that make BYOK
            // pooling and per-principal model grants real -- see
            // kSchemaDdl's own comments on all three for the full
            // reasoning. Backfill: credential_pool_id is NULL for every
            // existing row (nothing was ever pooled before this), and the
            // two new tables start empty -- no principal has a standing
            // assignment or a model restriction anywhere pre-v47.
            SchemaMigration{
                47,
                [](Database& conn) -> std::expected<void, Error> {
                    return conn.execute(R"sql(
                        ALTER TABLE credential ADD COLUMN credential_pool_id TEXT;
                        CREATE INDEX credential_pool_idx ON credential(credential_pool_id);

                        CREATE TABLE credential_assignment (
                            principal_id  INTEGER NOT NULL REFERENCES principal(principal_id) ON DELETE CASCADE,
                            endpoint_id   TEXT NOT NULL REFERENCES endpoint(endpoint_id) ON DELETE CASCADE,
                            credential_id TEXT NOT NULL REFERENCES credential(credential_id) ON DELETE CASCADE,
                            assigned_at   TEXT,
                            PRIMARY KEY (principal_id, endpoint_id)
                        );

                        CREATE TABLE principal_endpoint_grant (
                            principal_id    INTEGER NOT NULL REFERENCES principal(principal_id) ON DELETE CASCADE,
                            endpoint_id     TEXT NOT NULL REFERENCES endpoint(endpoint_id) ON DELETE CASCADE,
                            allowed_models  TEXT NOT NULL,
                            author_id       INTEGER REFERENCES principal(principal_id),
                            updated_at      TEXT,
                            PRIMARY KEY (principal_id, endpoint_id)
                        );
                    )sql");
                },
            },
            // v47 -> v48: orchestrator(
            // action="launch") needs to write a `session --spawned_by-->
            // session` work_link (a lead agent's own delegation tree), but
            // work_link.owner_kind's CHECK only ever admitted 'plan',
            // 'task', 'question' -- 'session' was allowed as a target_kind
            // (create_agent_session's own origin link) but never as an
            // owner. Same rebuild as v21's own 'question' addition
            // (Schema.cpp's kMigrations, v20->v21): SQLite CHECKs are
            // immutable, and nothing references work_link by FK, so
            // create/copy/drop/rename, no repointing. Nothing to backfill
            // -- no row before this migration could possibly have
            // owner_kind='session', the CHECK forbade it.
            SchemaMigration{
                48,
                [](Database& conn) -> std::expected<void, Error> {
                    return conn.execute(R"sql(
                        CREATE TABLE work_link_v48 (
                            owner_kind  TEXT NOT NULL CHECK(owner_kind IN ('plan','task','question','session')),
                            owner_id    TEXT NOT NULL,
                            target_kind TEXT NOT NULL,
                            target_id   TEXT NOT NULL,
                            relation    TEXT NOT NULL,
                            PRIMARY KEY(owner_kind, owner_id, target_kind, target_id, relation)
                        );
                        INSERT INTO work_link_v48 SELECT owner_kind, owner_id, target_kind, target_id, relation FROM work_link;
                        DROP TABLE work_link;
                        ALTER TABLE work_link_v48 RENAME TO work_link;
                    )sql");
                },
            },
            // v48 -> v49: the roster —
            // agent_profile, a NEW table, plus agent_session.role
            // (nullable ADD COLUMN, same as every other optional
            // session-metadata column — v30's model/permission_mode/
            // effort, v37's endpoint_id — no backfill: no pre-v49 session
            // was ever launched via a named role, the CHECK-free NULL
            // default is the honest answer). See kSchemaDdl's own
            // comments on both for the full reasoning.
            //
            // Replay-safety: every
            // historical rewind test in schema_migration_test.cpp only
            // undoes ITS OWN target change before setting schema_version
            // back and calling ensure_schema — it does NOT also undo
            // every migration added AFTER it was written. Those tests
            // start with a db already fully current (the FIRST
            // ensure_schema call at their own top, via kSchemaDdl), so by
            // the time replay reaches v49, agent_session already HAS
            // `role` whenever a test's own rewind script never touched
            // agent_session at all — a plain ALTER TABLE ADD COLUMN would
            // then fail with "duplicate column name." CREATE TABLE/INDEX
            // get the same treatment via IF NOT EXISTS (goal_stage's own
            // v26 precedent for this identical class of problem);
            // ADD COLUMN has no portable IF NOT EXISTS this codebase
            // relies on elsewhere, so it's guarded in C++ instead.
            SchemaMigration{
                49,
                [](Database& conn) -> std::expected<void, Error> {
                    auto columns = Statement::create(conn, "SELECT 1 FROM pragma_table_info('agent_session') WHERE name = 'role'");
                    if (!columns)
                    {
                        return std::unexpected(columns.error());
                    }
                    auto has_role = columns->step();
                    if (!has_role)
                    {
                        return std::unexpected(has_role.error());
                    }
                    if (!*has_role)
                    {
                        if (auto r = conn.execute("ALTER TABLE agent_session ADD COLUMN role TEXT;"); !r)
                        {
                            return r;
                        }
                    }

                    return conn.execute(R"sql(
                        CREATE TABLE IF NOT EXISTS agent_profile (
                            profile_id            TEXT PRIMARY KEY,
                            workspace_id          INTEGER NOT NULL REFERENCES workspace(workspace_id),
                            name                  TEXT NOT NULL,
                            role                  TEXT NOT NULL,
                            endpoint_id           TEXT REFERENCES endpoint(endpoint_id) ON DELETE SET NULL,
                            model                 TEXT,
                            effort                TEXT,
                            permission_mode       TEXT,
                            system_prompt_append  TEXT,
                            allowed_tools         TEXT,
                            author_id             INTEGER REFERENCES principal(principal_id),
                            created_at            TEXT,
                            updated_at            TEXT,
                            UNIQUE(workspace_id, name)
                        );

                        CREATE INDEX IF NOT EXISTS agent_profile_workspace_idx ON agent_profile(workspace_id);
                    )sql");
                },
            },
            // v49 -> v50: session_report, a NEW
            // table — IF NOT EXISTS per this file's own v49/v26 replay-
            // safety lesson (see kSchemaDdl's own comment on this table
            // for the full field reasoning).
            SchemaMigration{
                50,
                [](Database& conn) -> std::expected<void, Error> {
                    return conn.execute(R"sql(
                        CREATE TABLE IF NOT EXISTS session_report (
                            report_id      TEXT PRIMARY KEY,
                            session_id     TEXT NOT NULL REFERENCES agent_session(session_id) ON DELETE CASCADE,
                            outcome        TEXT NOT NULL,
                            summary        TEXT,
                            files_changed  TEXT,
                            tests_run      TEXT,
                            open_questions TEXT,
                            author_id      INTEGER REFERENCES principal(principal_id),
                            created_at     TEXT
                        );

                        CREATE INDEX IF NOT EXISTS session_report_session_idx ON session_report(session_id, created_at);
                    )sql");
                },
            },
            // v50 -> v51: work_claim, a NEW table
            // — IF NOT EXISTS per the v49 replay-safety lesson (see
            // kSchemaDdl's own comment on this table for the full field
            // reasoning).
            SchemaMigration{
                51,
                [](Database& conn) -> std::expected<void, Error> {
                    return conn.execute(R"sql(
                        CREATE TABLE IF NOT EXISTS work_claim (
                            task_id     TEXT PRIMARY KEY REFERENCES task(task_id) ON DELETE CASCADE,
                            session_id  TEXT NOT NULL REFERENCES agent_session(session_id) ON DELETE CASCADE,
                            claimed_at  TEXT NOT NULL,
                            expires_at  TEXT,
                            author_id   INTEGER REFERENCES principal(principal_id)
                        );

                        CREATE INDEX IF NOT EXISTS work_claim_session_idx ON work_claim(session_id);
                    )sql");
                },
            },
            // v51 -> v52: agent_watch, a NEW
            // table — IF NOT EXISTS per the v49 replay-safety lesson
            // (see kSchemaDdl's own comment on this table for the full
            // field reasoning).
            SchemaMigration{
                52,
                [](Database& conn) -> std::expected<void, Error> {
                    return conn.execute(R"sql(
                        CREATE TABLE IF NOT EXISTS agent_watch (
                            watch_id           TEXT PRIMARY KEY,
                            workspace_id       INTEGER NOT NULL REFERENCES workspace(workspace_id),
                            watcher_session_id TEXT NOT NULL REFERENCES agent_session(session_id) ON DELETE CASCADE,
                            target_session_id  TEXT NOT NULL REFERENCES agent_session(session_id) ON DELETE CASCADE,
                            on_condition       TEXT NOT NULL CHECK(on_condition IN ('needs_input','exited','question')),
                            status             TEXT NOT NULL DEFAULT 'active' CHECK(status IN ('active','fired')),
                            created_at         TEXT NOT NULL,
                            fired_at           TEXT,
                            author_id          INTEGER REFERENCES principal(principal_id)
                        );

                        CREATE INDEX IF NOT EXISTS agent_watch_watcher_idx ON agent_watch(watcher_session_id, status);
                        CREATE INDEX IF NOT EXISTS agent_watch_target_idx ON agent_watch(target_session_id, status);
                        CREATE INDEX IF NOT EXISTS agent_watch_workspace_fired_idx ON agent_watch(workspace_id, status, fired_at);
                    )sql");
                },
            },
            // v52 -> v53: agent_profile.
            // can_delegate — see kSchemaDdl's own comment on this table for
            // the full reasoning. Plain nullable-free ADD COLUMN (DEFAULT 0
            // backfills every existing profile to today's behavior), guarded
            // by the same pragma_table_info check v49's own `role` ALTER
            // needed — agent_profile is a pre-existing table by this rung
            // (created at v49), so a full-history replay starting from a
            // fresh (kSchemaDdl-created, already-current) database that some
            // earlier rewind test never touched agent_profile in would
            // otherwise hit "duplicate column name" here, same class of
            // problem as that v49 comment already documents in full.
            SchemaMigration{
                53,
                [](Database& conn) -> std::expected<void, Error> {
                    auto columns =
                        Statement::create(conn, "SELECT 1 FROM pragma_table_info('agent_profile') WHERE name = 'can_delegate'");
                    if (!columns)
                    {
                        return std::unexpected(columns.error());
                    }
                    auto has_can_delegate = columns->step();
                    if (!has_can_delegate)
                    {
                        return std::unexpected(has_can_delegate.error());
                    }
                    if (*has_can_delegate)
                    {
                        return {};
                    }
                    return conn.execute("ALTER TABLE agent_profile ADD COLUMN can_delegate INTEGER NOT NULL DEFAULT 0;");
                },
            },
            // v53 -> v54:
            // agent_profile.can_notify_users -- see kSchemaDdl's own
            // comment on this column for the full reasoning. Same guard
            // shape as v53's own can_delegate ALTER just above (agent_
            // profile is a pre-existing table by this rung, created at
            // v49) -- a full-history replay starting from a fresh,
            // already-current database that some earlier rewind test
            // never touched agent_profile in would otherwise hit
            // "duplicate column name" here.
            SchemaMigration{
                54,
                [](Database& conn) -> std::expected<void, Error> {
                    auto columns = Statement::create(
                        conn, "SELECT 1 FROM pragma_table_info('agent_profile') WHERE name = 'can_notify_users'");
                    if (!columns)
                    {
                        return std::unexpected(columns.error());
                    }
                    auto has_can_notify_users = columns->step();
                    if (!has_can_notify_users)
                    {
                        return std::unexpected(has_can_notify_users.error());
                    }
                    if (*has_can_notify_users)
                    {
                        return {};
                    }
                    return conn.execute("ALTER TABLE agent_profile ADD COLUMN can_notify_users INTEGER NOT NULL DEFAULT 0;");
                },
            },
            // v54 -> v55:
            // agent_notification, a NEW table -- see kSchemaDdl's own
            // comment on this table for the full reasoning. IF NOT EXISTS
            // per the v49 replay-safety lesson, same as agent_watch's own
            // v52 migration.
            SchemaMigration{
                55,
                [](Database& conn) -> std::expected<void, Error> {
                    return conn.execute(R"sql(
                        CREATE TABLE IF NOT EXISTS agent_notification (
                            notification_id TEXT PRIMARY KEY,
                            workspace_id     INTEGER NOT NULL REFERENCES workspace(workspace_id),
                            session_id       TEXT NOT NULL REFERENCES agent_session(session_id) ON DELETE CASCADE,
                            message          TEXT NOT NULL,
                            status           TEXT NOT NULL DEFAULT 'active' CHECK(status IN ('active','dismissed')),
                            created_at       TEXT NOT NULL,
                            dismissed_at     TEXT,
                            author_id        INTEGER REFERENCES principal(principal_id)
                        );

                        CREATE INDEX IF NOT EXISTS agent_notification_workspace_idx ON agent_notification(workspace_id, status, created_at);
                        CREATE INDEX IF NOT EXISTS agent_notification_session_idx ON agent_notification(session_id, status);
                    )sql");
                },
            },
            // v55 -> v56: agent_session gains turn_count/tool_call_count/
            // files_touched (REAL incremental counters, bumped by the SSE
            // relay's own drain path going forward -- see kSchemaDdl's own
            // comment on these columns) plus counters_synced_event_id (the
            // cursor bookkeeping that makes "incremental" possible without
            // a full rescan on every drain tick). agent_session_touched_file
            // is a NEW table (files_touched's dedup backing). pragma_
            // table_info guards on each ALTER, same v53/v54 replay-safety
            // shape -- a full-history replay starting from a fresh,
            // already-current database that some earlier rewind test
            // didn't also rewind agent_session's own columns in would
            // otherwise hit "duplicate column name" here.
            SchemaMigration{
                56,
                [](Database& conn) -> std::expected<void, Error> {
                    for (const auto& [column, ddl] : std::vector<std::pair<std::string, std::string>>{
                             {"turn_count", "ALTER TABLE agent_session ADD COLUMN turn_count INTEGER NOT NULL DEFAULT 0;"},
                             {"tool_call_count", "ALTER TABLE agent_session ADD COLUMN tool_call_count INTEGER NOT NULL DEFAULT 0;"},
                             {"files_touched", "ALTER TABLE agent_session ADD COLUMN files_touched INTEGER NOT NULL DEFAULT 0;"},
                             {"counters_synced_event_id",
                              "ALTER TABLE agent_session ADD COLUMN counters_synced_event_id INTEGER NOT NULL DEFAULT 0;"},
                         })
                    {
                        auto columns =
                            Statement::create(conn, "SELECT 1 FROM pragma_table_info('agent_session') WHERE name = '" + column + "'");
                        if (!columns)
                        {
                            return std::unexpected(columns.error());
                        }
                        auto has_column = columns->step();
                        if (!has_column)
                        {
                            return std::unexpected(has_column.error());
                        }
                        if (*has_column)
                        {
                            continue;
                        }
                        if (auto r = conn.execute(ddl); !r)
                        {
                            return r;
                        }
                    }

                    if (auto r = conn.execute(R"sql(
                        CREATE TABLE IF NOT EXISTS agent_session_touched_file (
                            session_id TEXT NOT NULL REFERENCES agent_session(session_id) ON DELETE CASCADE,
                            file_path  TEXT NOT NULL,
                            PRIMARY KEY(session_id, file_path)
                        );
                    )sql");
                        !r)
                    {
                        return r;
                    }

                    return migrate_v56_backfill_agent_session_counters(conn);
                },
            },
            // v56 -> v57: six workspace/repo-scoped columns had NO
            // index, so every repo-scoped symbol/memory lookup and every
            // workspace-scoped memory/plan/task/goal/question listing did
            // a full SCAN of the whole table across every repo/workspace
            // in the shared DB, not just the caller's own rows, as
            // EXPLAIN QUERY PLAN shows. Purely additive, no existing table touched
            // structurally — CREATE INDEX IF NOT EXISTS per this file's
            // replay-safety convention (a full-history replay starting
            // from an already-current DB must not fail with "index already
            // exists"). See kSchemaDdl's own comments beside symbol_repo_idx/
            // memory_workspace_idx/memory_repo_idx/plan_workspace_idx/
            // task_workspace_idx/goal_workspace_idx/question_workspace_idx
            // for the full per-table reasoning.
            SchemaMigration{
                57,
                [](Database& conn) -> std::expected<void, Error> {
                    return conn.execute(R"sql(
                        CREATE INDEX IF NOT EXISTS symbol_repo_idx ON symbol(repo_id);
                        CREATE INDEX IF NOT EXISTS memory_workspace_idx ON memory(workspace_id);
                        CREATE INDEX IF NOT EXISTS memory_repo_idx ON memory(repo_id);
                        CREATE INDEX IF NOT EXISTS plan_workspace_idx ON plan(workspace_id);
                        CREATE INDEX IF NOT EXISTS task_workspace_idx ON task(workspace_id);
                        CREATE INDEX IF NOT EXISTS goal_workspace_idx ON goal(workspace_id);
                        CREATE INDEX IF NOT EXISTS question_workspace_idx ON question(workspace_id);
                    )sql");
                },
            },
            // v57 -> v58: agent_profile.max_delegation_depth
            // -- see kSchemaDdl's own comment on this column for the full
            // reasoning. Same pragma_table_info guard shape as v53/v54/
            // v56's own ALTERs (agent_profile is a pre-existing table by
            // this rung, created at v49) -- a full-history replay
            // starting from a fresh, already-current database that some
            // earlier rewind test never touched agent_profile in would
            // otherwise hit "duplicate column name" here.
            //
            // Backfills every EXISTING can_delegate=1 profile to 5 (the
            // effective "unbounded" depth the old binary gate already
            // granted them) so a profile already relied on for real
            // delegation today (e.g. the seeded "Overseer") keeps working
            // unchanged once ToolsOrchestrator.cpp's enforcement switches
            // over to this column. Every other profile defaults to 0 ("no
            // delegation allowed") -- can_
            // delegate itself is left in place, untouched by this
            // migration.
            SchemaMigration{
                58,
                [](Database& conn) -> std::expected<void, Error> {
                    auto columns = Statement::create(
                        conn, "SELECT 1 FROM pragma_table_info('agent_profile') WHERE name = 'max_delegation_depth'");
                    if (!columns)
                    {
                        return std::unexpected(columns.error());
                    }
                    auto has_max_delegation_depth = columns->step();
                    if (!has_max_delegation_depth)
                    {
                        return std::unexpected(has_max_delegation_depth.error());
                    }
                    if (*has_max_delegation_depth)
                    {
                        return {};
                    }
                    if (auto r = conn.execute("ALTER TABLE agent_profile ADD COLUMN max_delegation_depth INTEGER NOT NULL DEFAULT 0;");
                        !r)
                    {
                        return r;
                    }
                    return conn.execute("UPDATE agent_profile SET max_delegation_depth = 5 WHERE can_delegate = 1;");
                },
            },
            // v58 -> v59: agent_session gains
            // os_pid -- see kSchemaDdl's own comment on this column for the
            // full reasoning (a row
            // whose owning registry is unreachable had no fallback
            // identifier at all). Same pragma_table_info guard shape as
            // v53/v54/v56/v58's own ALTERs -- a full-history replay
            // starting from a fresh, already-current database that some
            // earlier rewind test never touched agent_session in would
            // otherwise hit "duplicate column name" here. Purely additive,
            // NULL for every existing row -- no backfill is possible (a
            // pre-v59 row's real pid, if its process is even still alive,
            // was never recorded anywhere this migration could read it
            // back from).
            SchemaMigration{
                59,
                [](Database& conn) -> std::expected<void, Error> {
                    auto columns = Statement::create(conn, "SELECT 1 FROM pragma_table_info('agent_session') WHERE name = 'os_pid'");
                    if (!columns)
                    {
                        return std::unexpected(columns.error());
                    }
                    auto has_os_pid = columns->step();
                    if (!has_os_pid)
                    {
                        return std::unexpected(has_os_pid.error());
                    }
                    if (*has_os_pid)
                    {
                        return {};
                    }
                    return conn.execute("ALTER TABLE agent_session ADD COLUMN os_pid INTEGER;");
                },
            },
            // v59 -> v60: `repo.build_profile_json`, the cached resolved BuildProfile
            // JSON (Build/BuildProfileDetector.cpp's own
            // resolve_and_cache_build_profile is the only writer). Same
            // pragma_table_info guard shape as v59's own ALTER just above
            // — a full-history replay starting from a fresh, already-
            // current database that some earlier rewind test never
            // touched `repo` in would otherwise hit "duplicate column
            // name" here. Purely additive, NULL for every existing row —
            // no backfill is possible (resolving a profile needs a real
            // local checkout to walk, which this migration has no access
            // to; the next read through resolve_and_cache_build_profile
            // fills it in honestly instead).
            SchemaMigration{
                60,
                [](Database& conn) -> std::expected<void, Error> {
                    auto columns = Statement::create(conn, "SELECT 1 FROM pragma_table_info('repo') WHERE name = 'build_profile_json'");
                    if (!columns)
                    {
                        return std::unexpected(columns.error());
                    }
                    auto has_column = columns->step();
                    if (!has_column)
                    {
                        return std::unexpected(has_column.error());
                    }
                    if (*has_column)
                    {
                        return {};
                    }
                    return conn.execute("ALTER TABLE repo ADD COLUMN build_profile_json TEXT;");
                },
            },
            // v60 -> v61 ("orchestrator wait is unreliable
            // as a blocking primitive") -- see kSchemaDdl's own comment on
            // reported_at/report_outcome above for the full reasoning.
            // Purely additive, NULL for every existing row -- a pre-v61 row
            // simply has never had orchestrator(action="report") observed
            // through this new column (its session_report rows, if any,
            // are untouched and still readable via get_latest_session_
            // report; this migration does not backfill from them, since
            // "the latest report as of the migration" is not the same
            // fact as "reported since wait began" and backfilling would
            // manufacture a transition that never actually happened at
            // migration time). Renumbered from the original v60: v60 was
            // taken by the `repo.build_profile_json` migration just above,
            // merged first.
            SchemaMigration{
                61,
                [](Database& conn) -> std::expected<void, Error> {
                    auto columns =
                        Statement::create(conn, "SELECT 1 FROM pragma_table_info('agent_session') WHERE name = 'reported_at'");
                    if (!columns)
                    {
                        return std::unexpected(columns.error());
                    }
                    auto has_reported_at = columns->step();
                    if (!has_reported_at)
                    {
                        return std::unexpected(has_reported_at.error());
                    }
                    if (*has_reported_at)
                    {
                        return {};
                    }
                    if (auto r = conn.execute("ALTER TABLE agent_session ADD COLUMN reported_at TEXT;"); !r)
                    {
                        return r;
                    }
                    return conn.execute("ALTER TABLE agent_session ADD COLUMN report_outcome TEXT;");
                },
            },
            // v61 -> v62: see kSchemaDdl's own
            // comment beside symbol_current_qualified_name_idx/_name_idx/
            // _file_id_idx for the full reasoning -- resolve_one's rung
            // 1/3 candidate lookups and the new per-file chunk
            // queries were both full table scans over symbol_current with
            // no index to use. Purely additive, CREATE INDEX IF NOT EXISTS
            // per this file's replay-safety convention (v57's own
            // precedent) -- no existing table touched structurally, no
            // data changes, safe on any existing database.
            SchemaMigration{
                62,
                [](Database& conn) -> std::expected<void, Error> {
                    return conn.execute(R"sql(
                        CREATE INDEX IF NOT EXISTS symbol_current_qualified_name_idx ON symbol_current(qualified_name);
                        CREATE INDEX IF NOT EXISTS symbol_current_name_idx ON symbol_current(name);
                        CREATE INDEX IF NOT EXISTS symbol_current_file_id_idx ON symbol_current(file_id);
                    )sql");
                },
            },
            // v62 -> v63 -- agent_profile.
            // enable_permission_prompts and agent_session.
            // enable_permission_prompts -- see kSchemaDdl's own comments on
            // each column for the full reasoning. Same pragma_table_info
            // guard shape as v53/v54/v58's own ALTERs on agent_profile and
            // v59/v61's own ALTERs on agent_session (both pre-existing
            // tables by this rung) -- a full-history replay starting from a
            // fresh, already-current database that some earlier rewind
            // test never touched either table in would otherwise hit
            // "duplicate column name" here. Purely additive, DEFAULT 0 for
            // every existing row on both tables -- the honest "this
            // profile/session predates the opt-in, so it never had
            // --permission-prompt-tool wired" default, no backfill
            // possible or desired.
            SchemaMigration{
                63,
                [](Database& conn) -> std::expected<void, Error> {
                    auto profile_columns = Statement::create(
                        conn, "SELECT 1 FROM pragma_table_info('agent_profile') WHERE name = 'enable_permission_prompts'");
                    if (!profile_columns)
                    {
                        return std::unexpected(profile_columns.error());
                    }
                    auto profile_has_column = profile_columns->step();
                    if (!profile_has_column)
                    {
                        return std::unexpected(profile_has_column.error());
                    }
                    if (!*profile_has_column)
                    {
                        if (auto r = conn.execute("ALTER TABLE agent_profile ADD COLUMN enable_permission_prompts INTEGER NOT NULL DEFAULT 0;");
                            !r)
                        {
                            return r;
                        }
                    }

                    auto session_columns = Statement::create(
                        conn, "SELECT 1 FROM pragma_table_info('agent_session') WHERE name = 'enable_permission_prompts'");
                    if (!session_columns)
                    {
                        return std::unexpected(session_columns.error());
                    }
                    auto session_has_column = session_columns->step();
                    if (!session_has_column)
                    {
                        return std::unexpected(session_has_column.error());
                    }
                    if (*session_has_column)
                    {
                        return {};
                    }
                    return conn.execute("ALTER TABLE agent_session ADD COLUMN enable_permission_prompts INTEGER NOT NULL DEFAULT 0;");
                },
            },
            // v63 -> v64 --
            // tool_call arrives, a NEW table, nothing to backfill -- no
            // per-call audit existed before this rung (see kSchemaDdl's
            // own comment on this table for the full reasoning).
            // IF NOT EXISTS on all three statements here (unlike
            // kSchemaDdl's own plain CREATE TABLE/INDEX for the same
            // table just above) -- same replay-safety convention v57's
            // own symbol_current index migration already established
            // (see that SchemaMigration's comment just above this one):
            // an EARLIER rewind test (e.g. the v63 test just above,
            // written before this table existed) rewinds only ITS OWN
            // columns and does not know to drop tool_call, so a full-
            // history replay from that test's own rewound version
            // reaches this rung with tool_call already created by the
            // test's initial fresh ensure_schema call -- a plain CREATE
            // TABLE would hit "table tool_call already exists" there.
            SchemaMigration{
                64,
                [](Database& conn) -> std::expected<void, Error> {
                    return conn.execute(R"sql(
                        CREATE TABLE IF NOT EXISTS tool_call (
                            id           INTEGER PRIMARY KEY,
                            session_id   TEXT    NOT NULL,
                            name         TEXT    NOT NULL,
                            parameters   TEXT,
                            result       TEXT,
                            error        TEXT,
                            started_at   TEXT    NOT NULL,
                            completed_at TEXT,
                            duration_ms  INTEGER
                        );
                        CREATE INDEX IF NOT EXISTS tool_call_session_started_idx ON tool_call(session_id, started_at DESC);
                        CREATE INDEX IF NOT EXISTS tool_call_name_idx ON tool_call(name);
                    )sql");
                },
            },
            // v64 -> v65: the mailbox table + its priority/created claim
            // index. Purely additive -- CREATE TABLE/INDEX IF NOT EXISTS
            // per this file's replay-safety convention (v56/v57's own
            // precedent for a brand-new table), no existing table touched,
            // no data changes, safe on any existing database. See
            // kSchemaDdl's own comment on the mailbox table above for the
            // full design reasoning. Renumbered from the original v63->v64
            // to v64->v65 -- the tool_call table claimed v64 first; a
            // schema-version coordination, not a design change.
            SchemaMigration{
                65,
                [](Database& conn) -> std::expected<void, Error> {
                    return conn.execute(R"sql(
                        CREATE TABLE IF NOT EXISTS mailbox (
                            id       TEXT    PRIMARY KEY DEFAULT ('m_' || lower(hex(randomblob(16)))),
                            created  TEXT    NOT NULL DEFAULT (strftime('%Y-%m-%dT%H:%M:%fZ', 'now')),
                            queue    TEXT    NOT NULL,
                            body     TEXT    NOT NULL,
                            timeout  TEXT    NOT NULL DEFAULT (strftime('%Y-%m-%dT%H:%M:%fZ', 'now')),
                            received INTEGER NOT NULL DEFAULT 0,
                            priority INTEGER NOT NULL DEFAULT 0
                        ) STRICT;
                        CREATE INDEX IF NOT EXISTS mailbox_queue_priority_created_idx ON mailbox (queue, priority DESC, created);
                    )sql");
                },
            },
            // v65 -> v66 --
            // agent_session.report_seq. Same pragma_table_info guard shape
            // as v63's own ALTER on this same table (see kSchemaDdl's own
            // comment on this column for the full reasoning) -- a
            // full-history replay starting from a fresh, already-current
            // database some earlier rewind test never touched this table
            // in would otherwise hit "duplicate column name" here. Purely
            // additive, DEFAULT 0 for every existing row -- the honest
            // "this row predates the per-session report counter, so it
            // never bumped it" default; set_session_reported's own next
            // write (a fresh `orchestrator report` call) is what actually
            // moves it off 0.
            SchemaMigration{
                66,
                [](Database& conn) -> std::expected<void, Error> {
                    auto columns =
                        Statement::create(conn, "SELECT 1 FROM pragma_table_info('agent_session') WHERE name = 'report_seq'");
                    if (!columns)
                    {
                        return std::unexpected(columns.error());
                    }
                    auto has_column = columns->step();
                    if (!has_column)
                    {
                        return std::unexpected(has_column.error());
                    }
                    if (*has_column)
                    {
                        return {};
                    }
                    return conn.execute("ALTER TABLE agent_session ADD COLUMN report_seq INTEGER NOT NULL DEFAULT 0;");
                },
            },
            // v66 -> v67 -- build_job, purely
            // additive (a brand-new table, nothing to backfill on any
            // existing row of any other table). CREATE TABLE IF NOT
            // EXISTS/CREATE INDEX IF NOT EXISTS, same defensive shape v65's
            // own mailbox migration uses, so a full-history replay starting
            // from a fresh, already-current database never hits "table
            // already exists" here. See kSchemaDdl's own build_job comment
            // (this file, above) for the full column-by-column reasoning --
            // this migration produces the identical end shape.
            SchemaMigration{
                67,
                [](Database& conn) -> std::expected<void, Error> {
                    return conn.execute(R"sql(
                        CREATE TABLE IF NOT EXISTS build_job (
                            job_id       TEXT    PRIMARY KEY DEFAULT ('bj_' || lower(hex(randomblob(16)))),
                            session_id   TEXT,
                            origin_kind  TEXT,
                            origin_id    TEXT,
                            repo_id      INTEGER,
                            working_dir  TEXT    NOT NULL,
                            runner       TEXT    NOT NULL DEFAULT 'local',
                            action       TEXT    NOT NULL,
                            system       TEXT,
                            targets_json TEXT,
                            head_sha     TEXT,
                            status       TEXT    NOT NULL DEFAULT 'queued'
                                             CHECK(status IN ('queued','running','succeeded','failed','cancelled','orphaned')),
                            os_pid       INTEGER,
                            image_path   TEXT,
                            log_path     TEXT,
                            queued_at    TEXT    NOT NULL DEFAULT (strftime('%Y-%m-%dT%H:%M:%fZ', 'now')),
                            started_at   TEXT,
                            finished_at  TEXT,
                            exit_code    INTEGER,
                            summary_json TEXT,
                            verdict      TEXT,
                            attempt_of   TEXT
                        ) STRICT;

                        CREATE INDEX IF NOT EXISTS build_job_session_idx ON build_job(session_id, queued_at);
                        CREATE INDEX IF NOT EXISTS build_job_status_idx ON build_job(status);
                    )sql");
                },
            },
            // v67 -> v68 -- session_report.
            // merged_tip/gate_log, purely additive columns on an existing
            // table. Same pragma_table_info guard shape as v66's own ALTER
            // on agent_session (see that migration's own comment) -- a
            // full-history replay starting from a fresh, already-current
            // database never hits "duplicate column name" here. Checking
            // just merged_tip's presence is enough: both columns are added
            // by this one migration function, so either both already exist
            // or neither does. NULL/purely additive for every existing
            // row -- nothing to backfill, see kSchemaDdl's own comment on
            // this table for the full column reasoning.
            SchemaMigration{
                68,
                [](Database& conn) -> std::expected<void, Error> {
                    auto columns =
                        Statement::create(conn, "SELECT 1 FROM pragma_table_info('session_report') WHERE name = 'merged_tip'");
                    if (!columns)
                    {
                        return std::unexpected(columns.error());
                    }
                    auto has_column = columns->step();
                    if (!has_column)
                    {
                        return std::unexpected(has_column.error());
                    }
                    if (*has_column)
                    {
                        return {};
                    }
                    return conn.execute(
                        "ALTER TABLE session_report ADD COLUMN merged_tip TEXT;"
                        "ALTER TABLE session_report ADD COLUMN gate_log TEXT;");
                },
            },
            // v68 -> v69: agent_profile.
            // can_build_primary_checkout -- see kSchemaDdl's own comment
            // on this column for the full reasoning. Same pragma_table_
            // info guard shape as v53/v54/v58/v63's own ALTERs on this
            // same table -- a full-history replay starting from a fresh,
            // already-current database that some earlier rewind test
            // never touched this table in would otherwise hit "duplicate
            // column name" here. Purely additive, DEFAULT 0 for every
            // existing row -- the honest "this profile predates the
            // opt-in, so it never had primary-checkout access" default,
            // no backfill possible or desired, and no name-based
            // exception for any pre-existing profile (including a seeded
            // Chief/Overseer row) -- a human flips this explicitly via
            // --edit-agent-profile or the roster UI, same as every other
            // capability flag on this table.
            //
            // Renumbered at rebase time from the original
            // v67->v69 (deliberately skipping v68, since v68 was already
            // taken by the report gate's step)
            // to v68->v69 -- same "chain onto the real tip's
            // next-free rung" precedent v65's own comment (the mailbox/
            // tool_call collision) already documents. The report gate's own
            // v67->v68 step now lands immediately above this one in the
            // array, so the two chain together (67->68->69) with no gap.
            // v69 itself was not re-claimed by anyone else as of this
            // rebase, so only the connecting comment needed updating --
            // the target version number was already correct.
            SchemaMigration{
                69,
                [](Database& conn) -> std::expected<void, Error> {
                    auto columns = Statement::create(
                        conn, "SELECT 1 FROM pragma_table_info('agent_profile') WHERE name = 'can_build_primary_checkout'");
                    if (!columns)
                    {
                        return std::unexpected(columns.error());
                    }
                    auto has_column = columns->step();
                    if (!has_column)
                    {
                        return std::unexpected(has_column.error());
                    }
                    if (*has_column)
                    {
                        return {};
                    }
                    return conn.execute("ALTER TABLE agent_profile ADD COLUMN can_build_primary_checkout INTEGER NOT NULL DEFAULT 0;");
                },
            },
            // v69 -> v70: tool_call.tool_use_id, purely
            // additive on an existing table. Same pragma_table_info guard
            // shape as v66/v68's own ALTERs (see those migrations' own
            // comments) -- a full-history replay starting from a fresh,
            // already-current database never hits "duplicate column name"
            // here. NULL/purely additive for every existing row -- nothing
            // to backfill, see kSchemaDdl's own comment on this column for
            // the full reasoning.
            //
            // Renumbered at rebase time from the original
            // v68->v69 to v69->v70: an unrelated change
            // ("AgentProfile.
            // can_build_primary_checkout") landed first and took v69 for a
            // different column, landing directly above this migration in
            // the array. Same "chain onto the real tip's next-free rung"
            // precedent v65's own comment (the mailbox/tool_call
            // collision) already documents -- only the version numbers and
            // this connecting comment changed, the column/DDL logic is
            // untouched.
            SchemaMigration{
                70,
                [](Database& conn) -> std::expected<void, Error> {
                    auto columns =
                        Statement::create(conn, "SELECT 1 FROM pragma_table_info('tool_call') WHERE name = 'tool_use_id'");
                    if (!columns)
                    {
                        return std::unexpected(columns.error());
                    }
                    auto has_column = columns->step();
                    if (!has_column)
                    {
                        return std::unexpected(has_column.error());
                    }
                    if (*has_column)
                    {
                        return {};
                    }
                    return conn.execute("ALTER TABLE tool_call ADD COLUMN tool_use_id TEXT;");
                },
            },
            // v70 -> v71:
            // session_report.reporter_session_id,
            // purely additive on an existing table. Same pragma_table_info
            // guard shape as v66/v68/v70's own ALTERs (see those
            // migrations' own comments) -- a full-history replay starting
            // from a fresh, already-current database never hits "duplicate
            // column name" here. NULL/purely additive for every existing
            // row -- nothing to backfill, see kSchemaDdl's own comment on
            // this column for the full reasoning.
            SchemaMigration{
                71,
                [](Database& conn) -> std::expected<void, Error> {
                    auto columns = Statement::create(
                        conn, "SELECT 1 FROM pragma_table_info('session_report') WHERE name = 'reporter_session_id'");
                    if (!columns)
                    {
                        return std::unexpected(columns.error());
                    }
                    auto has_column = columns->step();
                    if (!has_column)
                    {
                        return std::unexpected(has_column.error());
                    }
                    if (*has_column)
                    {
                        return {};
                    }
                    return conn.execute("ALTER TABLE session_report ADD COLUMN reporter_session_id TEXT;");
                },
            },
            // v71 -> v72 --
            // build_job.status gains 'orphaned-alive': the resolution to
            // BuildJobStore.hpp's own former DISCLOSED GAP paragraph (the
            // "pid alive, image matches" branch of reconcile_build_jobs_
            // at_startup used to leave such a row lying 'running' forever
            // even though no reader thread survives to observe it). SQLite
            // cannot ALTER a CHECK constraint, so same table-rebuild shape
            // v5->v6's own memory.kind-gains-'session' migration already
            // used (see that migration's own comment for the full FK/
            // transaction-safety reasoning -- identical here: build_job has
            // no incoming FK references from any other table, so the
            // rebuild is a plain create/copy/drop/rename with no dependent
            // rows to worry about). build_job_session_idx/build_job_
            // status_idx are recreated explicitly afterward -- DROP TABLE
            // takes its indexes down with it, unlike a plain column ALTER.
            //
            // Renumbered at rebase time from the original
            // v70->v71 to v71->v72: an unrelated change
            // (session_report.reporter_
            // session_id) landed first and took v71 for a different table,
            // landing directly above this migration in the array. Same
            // "chain onto the real tip's next-free rung" precedent v65's
            // own comment (the mailbox/tool_call collision) already
            // documents -- only the version number and this connecting
            // comment changed, the table-rebuild logic is untouched.
            SchemaMigration{
                72,
                [](Database& conn) -> std::expected<void, Error> {
                    return conn.execute(R"sql(
                        CREATE TABLE build_job_new (
                            job_id       TEXT    PRIMARY KEY DEFAULT ('bj_' || lower(hex(randomblob(16)))),
                            session_id   TEXT,
                            origin_kind  TEXT,
                            origin_id    TEXT,
                            repo_id      INTEGER,
                            working_dir  TEXT    NOT NULL,
                            runner       TEXT    NOT NULL DEFAULT 'local',
                            action       TEXT    NOT NULL,
                            system       TEXT,
                            targets_json TEXT,
                            head_sha     TEXT,
                            status       TEXT    NOT NULL DEFAULT 'queued'
                                             CHECK(status IN ('queued','running','succeeded','failed','cancelled','orphaned','orphaned-alive')),
                            os_pid       INTEGER,
                            image_path   TEXT,
                            log_path     TEXT,
                            queued_at    TEXT    NOT NULL DEFAULT (strftime('%Y-%m-%dT%H:%M:%fZ', 'now')),
                            started_at   TEXT,
                            finished_at  TEXT,
                            exit_code    INTEGER,
                            summary_json TEXT,
                            verdict      TEXT,
                            attempt_of   TEXT
                        ) STRICT;

                        -- v80 -- an EXPLICIT column list, never
                        -- `SELECT *`: v80 adds two more columns to build_job
                        -- (canary_baseline_json/canary_result), and this
                        -- rung's own source `build_job` can legitimately
                        -- already carry them by the time this runs (a fresh-
                        -- created database's own build_job is ALWAYS at the
                        -- current 24-column shape even while schema_version
                        -- itself sits at some older value mid-replay --
                        -- schema_migration_test.cpp's own rewind tests do
                        -- exactly this to re-exercise the historical ladder).
                        -- `SELECT *` would then hand INSERT 24 values for
                        -- build_job_new's own 22, failing with "table
                        -- build_job_new has 22 columns but 24 values were
                        -- supplied" -- naming every column explicitly, on
                        -- both sides, makes this rung immune to whatever the
                        -- source table's own column count is at replay time,
                        -- identical output for the honest, never-drifted case.
                        INSERT INTO build_job_new (job_id, session_id, origin_kind, origin_id, repo_id, working_dir, runner, action,
                            system, targets_json, head_sha, status, os_pid, image_path, log_path, queued_at, started_at, finished_at,
                            exit_code, summary_json, verdict, attempt_of)
                        SELECT job_id, session_id, origin_kind, origin_id, repo_id, working_dir, runner, action, system, targets_json,
                            head_sha, status, os_pid, image_path, log_path, queued_at, started_at, finished_at, exit_code, summary_json,
                            verdict, attempt_of
                        FROM build_job;
                        DROP TABLE build_job;
                        ALTER TABLE build_job_new RENAME TO build_job;

                        CREATE INDEX build_job_session_idx ON build_job(session_id, queued_at);
                        CREATE INDEX build_job_status_idx ON build_job(status);
                    )sql");
                },
            },
            // v72 -> v73
            // ("the older
            // solution feels much more robust. bit flags are clearly the
            // direction to take"): agent_profile.capability_flags, purely
            // additive on an existing table. Same pragma_table_info guard
            // shape as v53/v54/v58/v63/v69's own ALTERs on this same table
            // -- a full-history replay starting from a fresh, already-
            // current database that some earlier rewind test never
            // touched this table in would otherwise hit "duplicate column
            // name" here. DEFAULT 0 for every existing row -- no profile,
            // including a seeded Chief/Overseer row, starts with any bit
            // set; a human flips one on explicitly via --edit-agent-
            // profile or the roster UI, same as every other capability
            // flag on this table. See kSchemaDdl's own comment on this
            // column, and AgentProfileStore.hpp's AgentProfileCapability
            // enum, for the full reasoning and the first named bit
            // (kCapabilityReadAllTranscripts).
            SchemaMigration{
                73,
                [](Database& conn) -> std::expected<void, Error> {
                    auto columns =
                        Statement::create(conn, "SELECT 1 FROM pragma_table_info('agent_profile') WHERE name = 'capability_flags'");
                    if (!columns)
                    {
                        return std::unexpected(columns.error());
                    }
                    auto has_column = columns->step();
                    if (!has_column)
                    {
                        return std::unexpected(has_column.error());
                    }
                    if (*has_column)
                    {
                        return {};
                    }
                    return conn.execute("ALTER TABLE agent_profile ADD COLUMN capability_flags INTEGER NOT NULL DEFAULT 0;");
                },
            },
            // v73 -> v74 --
            // agent_notification.kind, purely additive on an
            // existing table. Same pragma_table_info guard shape as v66/
            // v68/v70/v71's own ALTERs (see those migrations' own
            // comments). DEFAULT 'user' backfills every pre-existing row to
            // the kind session(action="notify") itself always wrote before
            // this column existed -- kSchemaDdl's own comment on this
            // column has the full reasoning.
            SchemaMigration{
                74,
                [](Database& conn) -> std::expected<void, Error> {
                    auto columns = Statement::create(
                        conn, "SELECT 1 FROM pragma_table_info('agent_notification') WHERE name = 'kind'");
                    if (!columns)
                    {
                        return std::unexpected(columns.error());
                    }
                    auto has_column = columns->step();
                    if (!has_column)
                    {
                        return std::unexpected(has_column.error());
                    }
                    if (*has_column)
                    {
                        return {};
                    }
                    return conn.execute("ALTER TABLE agent_notification ADD COLUMN kind TEXT NOT NULL DEFAULT 'user';");
                },
            },
            // v74 -> v75 -- session_process, a
            // brand-new table (see kSchemaDdl's own comment on it). IF NOT
            // EXISTS so a re-run against a database that already has it
            // is a no-op, same idempotence the pragma-guarded ALTERs above
            // get from their own checks.
            SchemaMigration{
                75,
                [](Database& conn) -> std::expected<void, Error> {
                    return conn.execute(R"sql(
                        CREATE TABLE IF NOT EXISTS session_process (
                            session_id    TEXT NOT NULL,
                            pid           INTEGER NOT NULL,
                            start_time    INTEGER NOT NULL,
                            parent_pid    INTEGER,
                            image         TEXT,
                            command_line  TEXT,
                            first_seen_at TEXT NOT NULL,
                            PRIMARY KEY (session_id, pid, start_time)
                        );
                        CREATE INDEX IF NOT EXISTS session_process_identity_idx ON session_process(pid, start_time);
                    )sql");
                },
            },
            // v75 -> v76 --
            // gate_attestation arrives (kSchemaDdl's own
            // comment on the table has the full reasoning). v75 landed
            // first (session_process, rung just above) --
            // this rung was rebased on top of it rather than the originally
            // reserved-but-unused v75 slot. IF NOT EXISTS throughout, same
            // as every other table-creating rung: a full-history replay
            // starting from a fresh, already-current database must never
            // fail on "table already exists".
            SchemaMigration{
                76,
                [](Database& conn) -> std::expected<void, Error> {
                    return conn.execute(R"sql(
                            CREATE TABLE IF NOT EXISTS gate_attestation (
                                attestation_id TEXT    PRIMARY KEY DEFAULT ('ga_' || lower(hex(randomblob(16)))),
                                session_id     TEXT    NOT NULL,
                                commit_sha     TEXT    NOT NULL,
                                source         TEXT    NOT NULL CHECK(source IN ('build_job','manual')),
                                log_path       TEXT    NOT NULL,
                                cases_total    INTEGER,
                                cases_failed   INTEGER NOT NULL DEFAULT 0 CHECK(cases_failed = 0),
                                repo_id        INTEGER,
                                build_job_id   TEXT,
                                created_at     TEXT    NOT NULL DEFAULT (strftime('%Y-%m-%dT%H:%M:%fZ', 'now'))
                            ) STRICT;

                            CREATE INDEX IF NOT EXISTS gate_attestation_commit_idx ON gate_attestation(commit_sha, session_id);
                            CREATE INDEX IF NOT EXISTS gate_attestation_session_idx ON gate_attestation(session_id, created_at);
                    )sql");
                },
            },
            // v76 -> v77 --
            // session_report.filed_task_ids/evidence_paths, purely
            // additive on an existing table -- same pragma_table_info
            // guard shape as v66/v68/v70/v71's own ALTERs (see those
            // migrations' own comments). Both columns land in the same
            // rung since they're one feature's own two halves and neither
            // is useful without the other; guarded on filed_task_ids
            // alone (if that one's missing, evidence_paths is guaranteed
            // missing too -- they only ever land together, this rung is
            // the only writer of either).
            SchemaMigration{
                77,
                [](Database& conn) -> std::expected<void, Error> {
                    auto columns = Statement::create(
                        conn, "SELECT 1 FROM pragma_table_info('session_report') WHERE name = 'filed_task_ids'");
                    if (!columns)
                    {
                        return std::unexpected(columns.error());
                    }
                    auto has_column = columns->step();
                    if (!has_column)
                    {
                        return std::unexpected(has_column.error());
                    }
                    if (*has_column)
                    {
                        return {};
                    }
                    return conn.execute(
                        "ALTER TABLE session_report ADD COLUMN filed_task_ids TEXT;"
                        "ALTER TABLE session_report ADD COLUMN evidence_paths TEXT;");
                },
            },
            // v77 -> v78 --
            // workspace.refuse_self_close_tasks arrives (kSchemaDdl's
            // own comment on the column has the full reasoning). v77 landed
            // first (rung just above) -- this rung was
            // rebased on top of it rather than the originally reserved
            // number, same "v75 landed first, v76 rebased on top" precedent
            // two rungs up. Pragma-guarded so a full-history replay that
            // already has the column (fresh-create via kSchemaDdl) is a
            // no-op.
            SchemaMigration{
                78,
                [](Database& conn) -> std::expected<void, Error> {
                    auto columns =
                        Statement::create(conn, "SELECT 1 FROM pragma_table_info('workspace') WHERE name = 'refuse_self_close_tasks'");
                    if (!columns)
                    {
                        return std::unexpected(columns.error());
                    }
                    auto has_column = columns->step();
                    if (!has_column)
                    {
                        return std::unexpected(has_column.error());
                    }
                    if (*has_column)
                    {
                        return {};
                    }
                    return conn.execute("ALTER TABLE workspace ADD COLUMN refuse_self_close_tasks INTEGER NOT NULL DEFAULT 0;");
                },
            },
            // v78 -> v79
            // ("70 -- Contention and Orchestration Bug-Squash") --
            // agent_permission_denial arrives (kSchemaDdl's own comment on
            // the table, just above gate_attestation's indexes, has the
            // full reasoning). A brand-new table, same IF NOT EXISTS
            // discipline as every other table-creating rung (v75/v76) so a
            // full-history replay starting from a fresh, already-current
            // database never fails on "table already exists".
            SchemaMigration{
                79,
                [](Database& conn) -> std::expected<void, Error> {
                    return conn.execute(R"sql(
                        CREATE TABLE IF NOT EXISTS agent_permission_denial (
                            denial_id  INTEGER PRIMARY KEY,
                            session_id TEXT    NOT NULL,
                            tool_name  TEXT    NOT NULL,
                            tool_input TEXT    NOT NULL,
                            reason     TEXT,
                            created_at TEXT    NOT NULL DEFAULT (strftime('%Y-%m-%dT%H:%M:%fZ', 'now'))
                        );
                        CREATE INDEX IF NOT EXISTS agent_permission_denial_session_idx ON agent_permission_denial(session_id, denial_id);
                    )sql");
                },
            },
            // v79 -> v80 --
            // build_job.canary_baseline_json/
            // canary_result arrive (kSchemaDdl's own comment on the columns,
            // just above, has the full reasoning). Purely additive, no CHECK
            // constraint involved, so a plain pragma-guarded ALTER TABLE
            // suffices -- same shape as v71/v73/v77/v78's own ADD COLUMN
            // rungs, no table-rebuild needed (unlike v72's CHECK-constraint
            // change on this same table).
            SchemaMigration{
                80,
                [](Database& conn) -> std::expected<void, Error> {
                    auto columns = Statement::create(
                        conn, "SELECT 1 FROM pragma_table_info('build_job') WHERE name = 'canary_baseline_json'");
                    if (!columns)
                    {
                        return std::unexpected(columns.error());
                    }
                    auto has_column = columns->step();
                    if (!has_column)
                    {
                        return std::unexpected(has_column.error());
                    }
                    if (*has_column)
                    {
                        return {};
                    }
                    return conn.execute(
                        "ALTER TABLE build_job ADD COLUMN canary_baseline_json TEXT NOT NULL DEFAULT '';"
                        "ALTER TABLE build_job ADD COLUMN canary_result TEXT NOT NULL DEFAULT '';");
                },
            },
            // v80 -> v81 -- message_thread
            // is a NEW table (IF NOT EXISTS, v49 replay-safety precedent);
            // mailbox gains thread_id/direction/read_at, all NULL-default so
            // every existing FollowUpQueue/build-wait row is untouched. No
            // CHECK/FK on the mailbox ALTER columns -- see kSchemaDdl's own
            // comment on them for why (ALTER-adding either against a live,
            // non-empty STRICT table is needless migration risk; validated
            // in MessageThreadStore.cpp instead). pragma_table_info guards,
            // same v53/v54/v80 replay-safety shape.
            SchemaMigration{
                81,
                [](Database& conn) -> std::expected<void, Error> {
                    if (auto r = conn.execute(R"sql(
                        CREATE TABLE IF NOT EXISTS message_thread (
                            thread_id         TEXT PRIMARY KEY,
                            workspace_id      INTEGER NOT NULL REFERENCES workspace(workspace_id),
                            origin_session_id TEXT NOT NULL REFERENCES agent_session(session_id) ON DELETE CASCADE,
                            origin_task_id    TEXT,
                            state             TEXT NOT NULL DEFAULT 'open' CHECK(state IN ('open','resolved')),
                            created_at        TEXT NOT NULL,
                            last_activity_at  TEXT NOT NULL
                        );
                        CREATE INDEX IF NOT EXISTS message_thread_workspace_idx ON message_thread(workspace_id, state, last_activity_at);
                        CREATE INDEX IF NOT EXISTS message_thread_origin_session_idx ON message_thread(origin_session_id);
                    )sql");
                        !r)
                    {
                        return r;
                    }

                    for (const auto& [column, ddl] : std::vector<std::pair<std::string, std::string>>{
                             {"thread_id", "ALTER TABLE mailbox ADD COLUMN thread_id TEXT;"},
                             {"direction", "ALTER TABLE mailbox ADD COLUMN direction TEXT;"},
                             {"read_at", "ALTER TABLE mailbox ADD COLUMN read_at TEXT;"},
                         })
                    {
                        auto columns = Statement::create(conn, "SELECT 1 FROM pragma_table_info('mailbox') WHERE name = ?");
                        if (!columns)
                        {
                            return std::unexpected(columns.error());
                        }
                        if (auto b = columns->bind(1, column); !b)
                        {
                            return std::unexpected(b.error());
                        }
                        auto has_column = columns->step();
                        if (!has_column)
                        {
                            return std::unexpected(has_column.error());
                        }
                        if (*has_column)
                        {
                            continue;
                        }
                        if (auto r = conn.execute(ddl); !r)
                        {
                            return r;
                        }
                    }
                    return conn.execute("CREATE INDEX IF NOT EXISTS mailbox_thread_idx ON mailbox (thread_id, direction, read_at);");
                },
            },
            // v81 -> v82 -- agent_session gains the six
            // usage_* counters (kSchemaDdl's own comment on them). Purely
            // additive, NOT NULL DEFAULT 0, so every existing row reads as
            // "no usage recorded" -- the honest value, no backfill (the
            // transcript is not rescanned). pragma_table_info guards, same
            // v80/v81 replay-safety shape. Forward-only.
            SchemaMigration{
                82,
                [](Database& conn) -> std::expected<void, Error> {
                    for (const char* column :
                         {"usage_turns", "usage_input_tokens", "usage_cache_creation_tokens", "usage_cache_read_tokens",
                          "usage_output_tokens", "usage_context_tokens"})
                    {
                        auto columns = Statement::create(conn, "SELECT 1 FROM pragma_table_info('agent_session') WHERE name = ?");
                        if (!columns)
                        {
                            return std::unexpected(columns.error());
                        }
                        if (auto b = columns->bind(1, std::string_view(column)); !b)
                        {
                            return std::unexpected(b.error());
                        }
                        auto has_column = columns->step();
                        if (!has_column)
                        {
                            return std::unexpected(has_column.error());
                        }
                        if (*has_column)
                        {
                            continue;
                        }
                        if (auto r = conn.execute("ALTER TABLE agent_session ADD COLUMN " + std::string(column) + " INTEGER NOT NULL DEFAULT 0;");
                            !r)
                        {
                            return r;
                        }
                    }
                    return {};
                },
            },
            // v82 -> v83
            // -- the notes log. A task's `note` used to overwrite its single
            // close_note column; from v83 every note is ALSO one append-only
            // work_edit_history row (field_name 'note', text in `reason`),
            // the log a plan's notes already were. Backfill: each task's
            // existing close_note becomes exactly one note row, verbatim
            // (the only history that ever existed -- earlier values were
            // overwritten in place), dated at the task's updated_at (the
            // best available "last note" time; created_at if that is
            // empty). Plan notes are already rows: nothing to move.
            // close_note itself is left untouched (it stays the mirror of
            // the newest note). Replay-safe: the NOT EXISTS guard skips a
            // task that already has any note row, the index is IF NOT
            // EXISTS. Forward-only.
            SchemaMigration{
                83,
                [](Database& conn) -> std::expected<void, Error> {
                    if (auto r = conn.execute(
                            "CREATE INDEX IF NOT EXISTS work_edit_history_field_idx ON work_edit_history(entity_kind, entity_id, "
                            "field_name, edited_at);");
                        !r)
                    {
                        return r;
                    }
                    return conn.execute(
                        "INSERT INTO work_edit_history (history_id, entity_kind, entity_id, field_name, old_value, edited_by, "
                        "edited_at, reason) "
                        "SELECT lower(hex(randomblob(16))), 'task', t.task_id, 'note', NULL, NULL, "
                        "COALESCE(NULLIF(t.updated_at, ''), t.created_at), t.close_note FROM task t "
                        "WHERE t.close_note IS NOT NULL AND t.close_note <> '' AND NOT EXISTS (SELECT 1 FROM work_edit_history h "
                        "WHERE h.entity_kind = 'task' AND h.entity_id = t.task_id AND h.field_name = 'note') "
                        "ORDER BY COALESCE(NULLIF(t.updated_at, ''), t.created_at), t.task_id;");
                },
            },
            // v83 -> v84 -- agent_profile.context_mode +
            // context_threshold_tokens (AgentProfileStore.hpp), purely
            // additive, pragma_table_info-guarded like v53..v73's own ALTERs
            // on this table. Backfill, capability-based (never by profile
            // name -- the same shape v58 used for max_delegation_depth):
            // every can_delegate=1 profile is a lead, i.e. an observer
            // (Chief/Overseer), and gets kCapabilityContextObserver (1 << 2)
            // AND context_mode 'rotate' at the column-default threshold
            // (300000). Every
            // other profile keeps mode 'off', and so does a profile created
            // later (the CREATE TABLE default above stays 'off': whoever
            // creates one chooses in Settings). The backfill runs only in the
            // step that adds the columns, so a replay never re-flags or
            // re-enables a profile a human has since changed. Forward-only.
            SchemaMigration{
                84,
                [](Database& conn) -> std::expected<void, Error> {
                    auto columns = Statement::create(
                        conn, "SELECT 1 FROM pragma_table_info('agent_profile') WHERE name = 'context_mode'");
                    if (!columns)
                    {
                        return std::unexpected(columns.error());
                    }
                    auto has_column = columns->step();
                    if (!has_column)
                    {
                        return std::unexpected(has_column.error());
                    }
                    if (*has_column)
                    {
                        return {};
                    }
                    if (auto r = conn.execute(
                            "ALTER TABLE agent_profile ADD COLUMN context_mode TEXT NOT NULL DEFAULT 'off' "
                            "CHECK(context_mode IN ('off','rotate','compact'));");
                        !r)
                    {
                        return r;
                    }
                    if (auto r = conn.execute(
                            "ALTER TABLE agent_profile ADD COLUMN context_threshold_tokens INTEGER NOT NULL DEFAULT 300000;");
                        !r)
                    {
                        return r;
                    }
                    return conn.execute(
                        "UPDATE agent_profile SET capability_flags = (capability_flags | 4), context_mode = 'rotate' "
                        "WHERE can_delegate = 1;");
                },
            },
            // v84 -> v85 -- usage_archive (kSchemaDdl's own comment on
            // it): the per-owner sum of deleted sessions' usage. IF NOT
            // EXISTS makes a replay (or a fresh-created database) a no-op.
            // No backfill: the sessions already deleted are gone and their
            // counters with them. Forward-only.
            SchemaMigration{
                85,
                [](Database& conn) -> std::expected<void, Error> {
                    return conn.execute(
                        "CREATE TABLE IF NOT EXISTS usage_archive ("
                        "owner_kind TEXT NOT NULL CHECK(owner_kind IN ('plan','task','question')), "
                        "owner_id TEXT NOT NULL, "
                        "sessions INTEGER NOT NULL DEFAULT 0, "
                        "usage_turns INTEGER NOT NULL DEFAULT 0, "
                        "usage_input_tokens INTEGER NOT NULL DEFAULT 0, "
                        "usage_cache_creation_tokens INTEGER NOT NULL DEFAULT 0, "
                        "usage_cache_read_tokens INTEGER NOT NULL DEFAULT 0, "
                        "usage_output_tokens INTEGER NOT NULL DEFAULT 0, "
                        "PRIMARY KEY (owner_kind, owner_id));");
                },
            },
            // v85 -> v86 (threads outlive their sender) --
            // message_thread.origin_session_id goes from NOT NULL ... ON
            // DELETE CASCADE to nullable ON DELETE SET NULL, and the table
            // gains sender_role/sender_title (kSchemaDdl's own comment).
            // SQLite cannot ALTER a foreign key, so this is the v6/v72
            // table rebuild: foreign_keys stays ON (see v6's comment), and
            // nothing references message_thread (mailbox.thread_id has no
            // FK, v81), so the DROP fires no FK action. Explicit column
            // lists (v72's lesson); the indexes go with the DROP and are
            // recreated. Replay-safe: a table already in the v86 shape (a
            // fresh database rewound by a ladder test) skips the rebuild.
            // Then the snapshot is backfilled from each existing thread's
            // live session row, so a thread posted before v86 still keeps
            // its sender's role/title when that session is deleted later.
            SchemaMigration{
                86,
                [](Database& conn) -> std::expected<void, Error> {
                    // Scoped so the pragma statement is finalized before
                    // any DDL runs on this connection.
                    bool has_sender_columns = false;
                    bool already_v86 = false;
                    {
                        auto shape = Statement::create(
                            conn,
                            "SELECT (SELECT COUNT(*) FROM pragma_table_info('message_thread') WHERE name IN ('sender_role', 'sender_title')), "
                            "COALESCE((SELECT on_delete FROM pragma_foreign_key_list('message_thread') WHERE \"table\" = 'agent_session' "
                            "AND \"from\" = 'origin_session_id'), ''), "
                            "COALESCE((SELECT \"notnull\" FROM pragma_table_info('message_thread') WHERE name = 'origin_session_id'), 1)");
                        if (!shape)
                        {
                            return std::unexpected(shape.error());
                        }
                        auto row = shape->step();
                        if (!row)
                        {
                            return std::unexpected(row.error());
                        }
                        has_sender_columns = *row && shape->column_int64(0) == 2;
                        already_v86 = has_sender_columns && shape->column_text(1) == "SET NULL" && shape->column_int64(2) == 0;
                    }

                    if (!already_v86)
                    {
                        const std::string sender_source = has_sender_columns ? "sender_role, sender_title" : "NULL, NULL";
                        if (auto r = conn.execute(
                                "CREATE TABLE message_thread_v86 ("
                                "thread_id TEXT PRIMARY KEY, "
                                "workspace_id INTEGER NOT NULL REFERENCES workspace(workspace_id), "
                                "origin_session_id TEXT REFERENCES agent_session(session_id) ON DELETE SET NULL, "
                                "origin_task_id TEXT, "
                                "state TEXT NOT NULL DEFAULT 'open' CHECK(state IN ('open','resolved')), "
                                "created_at TEXT NOT NULL, "
                                "last_activity_at TEXT NOT NULL, "
                                "sender_role TEXT, "
                                "sender_title TEXT);"
                                "INSERT INTO message_thread_v86 (thread_id, workspace_id, origin_session_id, origin_task_id, state, "
                                "created_at, last_activity_at, sender_role, sender_title) "
                                "SELECT thread_id, workspace_id, origin_session_id, origin_task_id, state, created_at, last_activity_at, " +
                                sender_source +
                                " FROM message_thread;"
                                "DROP TABLE message_thread;"
                                "ALTER TABLE message_thread_v86 RENAME TO message_thread;"
                                "CREATE INDEX message_thread_workspace_idx ON message_thread(workspace_id, state, last_activity_at);"
                                "CREATE INDEX message_thread_origin_session_idx ON message_thread(origin_session_id);");
                            !r)
                        {
                            return r;
                        }
                    }

                    return conn.execute(
                        "UPDATE message_thread SET "
                        "sender_role = (SELECT s.role FROM agent_session s WHERE s.session_id = message_thread.origin_session_id), "
                        "sender_title = (SELECT s.title FROM agent_session s WHERE s.session_id = message_thread.origin_session_id) "
                        "WHERE sender_role IS NULL AND sender_title IS NULL "
                        "AND EXISTS (SELECT 1 FROM agent_session s WHERE s.session_id = message_thread.origin_session_id);");
                },
            },
            // v86 -> v87 -- workers compact in place (the setting stays
            // per profile in Settings > roster): every WORKER
            // profile -- can_delegate=0 and no observer bit (1 << 2,
            // kCapabilityContextObserver), i.e. Implementer / Senior
            // Implementer / Verifier / Investigator; capability-based, never
            // by name, the v58/v84 shape -- still at the v84 column defaults
            // (context_mode 'off' AND threshold 300000) gets 'compact' at
            // 150000. A worker whose mode or threshold a human already set is
            // left alone (an explicit 'off' at exactly 300000 cannot be told
            // apart from the default; the user turns it back off in Settings
            // and it stays off: see the marker). Leads/observers are not
            // touched (v84 gave leads 'rotate'). Pure data, no DDL: the
            // CREATE TABLE default stays 'off' (whoever creates a profile
            // chooses). Replay-safe: a meta table marker row records that the
            // backfill ran, so a replay from 86 never re-enables a profile a
            // human has since turned off. Forward-only.
            SchemaMigration{
                87,
                [](Database& conn) -> std::expected<void, Error> {
                    // The ledger table meta_table() finds: kaarne_meta on every database this build walks.
                    auto table = meta_table(conn);
                    if (!table)
                    {
                        return std::unexpected(table.error());
                    }
                    const std::string meta(table->value_or(kMetaTable));
                    bool already_backfilled = false;
                    {
                        auto marker = Statement::create(conn, "SELECT 1 FROM " + meta + " WHERE key = 'v87_worker_context_backfill'");
                        if (!marker)
                        {
                            return std::unexpected(marker.error());
                        }
                        auto row = marker->step();
                        if (!row)
                        {
                            return std::unexpected(row.error());
                        }
                        already_backfilled = *row;
                    }
                    if (already_backfilled)
                    {
                        return {};
                    }
                    if (auto r = conn.execute(
                            "UPDATE agent_profile SET context_mode = 'compact', context_threshold_tokens = 150000 "
                            "WHERE can_delegate = 0 AND (capability_flags & 4) = 0 "
                            "AND context_mode = 'off' AND context_threshold_tokens = 300000;");
                        !r)
                    {
                        return r;
                    }
                    return conn.execute("INSERT INTO " + meta + " (key, value) VALUES ('v87_worker_context_backfill', datetime('now'));");
                },
            },
            // v87 -> v88 --
            // agent_profile.default_brief_ref TEXT NULL: the rule-set ref a
            // launch/handoff applies when it names no briefRef. Purely
            // additive, pragma_table_info-guarded like v84's ALTERs; NULL for
            // every existing profile (the user sets it per profile). A
            // replay is a no-op. Forward-only.
            SchemaMigration{
                88,
                [](Database& conn) -> std::expected<void, Error> {
                    auto columns = Statement::create(
                        conn, "SELECT 1 FROM pragma_table_info('agent_profile') WHERE name = 'default_brief_ref'");
                    if (!columns)
                    {
                        return std::unexpected(columns.error());
                    }
                    auto has_column = columns->step();
                    if (!has_column)
                    {
                        return std::unexpected(has_column.error());
                    }
                    if (*has_column)
                    {
                        return {};
                    }
                    return conn.execute("ALTER TABLE agent_profile ADD COLUMN default_brief_ref TEXT;");
                },
            },
            // v88 -> v89 -- agent_session gains lineage_id /
            // rotation_iteration / rotated_from_session_id /
            // rotated_at_tokens (kSchemaDdl's own comment on them), a UNIQUE
            // partial index on rotated_from_session_id and a partial lineage
            // index, then a BACKFILL from the existing predecessor
            // --rotated_to--> successor session work_links. A link is used
            // only when BOTH ends exist as agent_session rows (an orphan
            // link stays NULL). Should legacy data hold a fork (one
            // predecessor with two rotated_to targets, or a successor with
            // two predecessors) the earliest-created target/predecessor
            // wins so the unique index can hold; a pure cycle has no root
            // and is never visited. Root = iteration 1 and lineage_id = its
            // own session id; each successor is +1 and inherits the
            // lineage. rotated_at_tokens stays NULL (the figure was never
            // recorded). Never-rotated rows stay all-NULL. Replay-safe:
            // pragma_table_info-guarded ADDs, IF NOT EXISTS indexes, and the
            // backfill only touches rows that are still all-NULL. Pure
            // SQL, forward-only.
            SchemaMigration{
                89,
                [](Database& conn) -> std::expected<void, Error> {
                    struct Column
                    {
                        const char* name;
                        const char* type;
                    };
                    for (const Column column : {Column{"lineage_id", "TEXT"}, Column{"rotation_iteration", "INTEGER"},
                                                Column{"rotated_from_session_id", "TEXT"}, Column{"rotated_at_tokens", "INTEGER"}})
                    {
                        auto columns = Statement::create(conn, "SELECT 1 FROM pragma_table_info('agent_session') WHERE name = ?");
                        if (!columns)
                        {
                            return std::unexpected(columns.error());
                        }
                        if (auto b = columns->bind(1, std::string_view(column.name)); !b)
                        {
                            return std::unexpected(b.error());
                        }
                        auto has_column = columns->step();
                        if (!has_column)
                        {
                            return std::unexpected(has_column.error());
                        }
                        if (*has_column)
                        {
                            continue;
                        }
                        if (auto r = conn.execute("ALTER TABLE agent_session ADD COLUMN " + std::string(column.name) + " " + column.type + ";");
                            !r)
                        {
                            return r;
                        }
                    }

                    if (auto r = conn.execute(R"sql(
                        WITH RECURSIVE
                        cand(p, s) AS (
                            SELECT DISTINCT wl.owner_id, wl.target_id
                            FROM work_link wl
                            JOIN agent_session ps ON ps.session_id = wl.owner_id
                            JOIN agent_session ss ON ss.session_id = wl.target_id
                            WHERE wl.owner_kind = 'session' AND wl.target_kind = 'session' AND wl.relation = 'rotated_to'
                              AND wl.owner_id <> wl.target_id
                        ),
                        kept(p, s) AS (
                            SELECT c.p, c.s FROM cand c
                            WHERE c.s = (SELECT c2.s FROM cand c2 JOIN agent_session s2 ON s2.session_id = c2.s
                                         WHERE c2.p = c.p ORDER BY COALESCE(s2.created_at, ''), s2.session_id LIMIT 1)
                              AND c.p = (SELECT c3.p FROM cand c3 JOIN agent_session p3 ON p3.session_id = c3.p
                                         WHERE c3.s = c.s ORDER BY COALESCE(p3.created_at, ''), p3.session_id LIMIT 1)
                        ),
                        chain(session_id, lineage, iter, pred) AS (
                            SELECT k.p, k.p, 1, NULL FROM kept k WHERE NOT EXISTS (SELECT 1 FROM kept k2 WHERE k2.s = k.p)
                            UNION ALL
                            SELECT k.s, ch.lineage, ch.iter + 1, k.p FROM kept k JOIN chain ch ON ch.session_id = k.p
                        )
                        UPDATE agent_session SET
                            lineage_id = (SELECT ch.lineage FROM chain ch WHERE ch.session_id = agent_session.session_id),
                            rotation_iteration = (SELECT ch.iter FROM chain ch WHERE ch.session_id = agent_session.session_id),
                            rotated_from_session_id = (SELECT ch.pred FROM chain ch WHERE ch.session_id = agent_session.session_id)
                        WHERE lineage_id IS NULL AND rotation_iteration IS NULL AND rotated_from_session_id IS NULL
                          AND session_id IN (SELECT session_id FROM chain);
                    )sql");
                        !r)
                    {
                        return r;
                    }

                    return conn.execute(
                        "CREATE UNIQUE INDEX IF NOT EXISTS agent_session_rotated_from_uidx ON agent_session(rotated_from_session_id) "
                        "WHERE rotated_from_session_id IS NOT NULL;"
                        "CREATE INDEX IF NOT EXISTS agent_session_lineage_idx ON agent_session(lineage_id, rotation_iteration) "
                        "WHERE lineage_id IS NOT NULL;");
                },
            },
            // v89 -> v90 -- explicit instruction mode.
            // agent_session gains instruction_mode ('replace'|'append',
            // default 'replace') + launch_context (default ''), agent_profile
            // gains instruction_mode (default 'replace'). Every existing row
            // keeps replacement semantics. Each ADD COLUMN is
            // pragma_table_info-guarded so a replay on an
            // already-migrated database is a no-op. Forward-only.
            SchemaMigration{
                90,
                [](Database& conn) -> std::expected<void, Error> {
                    struct Column
                    {
                        std::string_view table;
                        std::string_view name;
                        std::string_view ddl;
                    };
                    static constexpr Column kColumns[] = {
                        {"agent_session", "instruction_mode",
                         "ALTER TABLE agent_session ADD COLUMN instruction_mode TEXT NOT NULL DEFAULT 'replace' "
                         "CHECK(instruction_mode IN ('replace', 'append'));"},
                        {"agent_session", "launch_context",
                         "ALTER TABLE agent_session ADD COLUMN launch_context TEXT NOT NULL DEFAULT '';"},
                        {"agent_profile", "instruction_mode",
                         "ALTER TABLE agent_profile ADD COLUMN instruction_mode TEXT NOT NULL DEFAULT 'replace' "
                         "CHECK(instruction_mode IN ('replace', 'append'));"},
                    };
                    for (const auto& column : kColumns)
                    {
                        auto exists = Statement::create(
                            conn, "SELECT 1 FROM pragma_table_info(?1) WHERE name = ?2");
                        if (!exists)
                        {
                            return std::unexpected(exists.error());
                        }
                        if (auto b = exists->bind(1, column.table); !b)
                        {
                            return std::unexpected(b.error());
                        }
                        if (auto b = exists->bind(2, column.name); !b)
                        {
                            return std::unexpected(b.error());
                        }
                        auto has_column = exists->step();
                        if (!has_column)
                        {
                            return std::unexpected(has_column.error());
                        }
                        if (*has_column)
                        {
                            continue;
                        }
                        if (auto r = conn.execute(std::string(column.ddl)); !r)
                        {
                            return r;
                        }
                    }
                    return {};
                },
            },
            // v90 -> v91 -- the
            // harness-neutral delivery_attempt table + its 3 indexes
            // (DeliveryAttemptSchema.hpp). Purely additive: no existing table or row
            // is touched, legacy mailbox bodies stay byte-for-byte. Every
            // statement is IF NOT EXISTS, so a replay over an already-
            // migrated database is a no-op. Forward-only.
            SchemaMigration{
                91,
                [](Database& conn) -> std::expected<void, Error> { return conn.execute(std::string(kDeliveryAttemptDdl)); },
            },
            // v91 -> v92 -- agent_profile
            // gains a nullable `harness` (NULL = inherit the instance default
            // harness; no CHECK, same "plain TEXT" precedent as
            // agent_session.harness). Every existing profile stays NULL, i.e.
            // claude_code under the shipped default. The instance-level
            // default_harness + codex_enabled live in kaarne_meta rows
            // (written only on demand; absent = claude_code / disabled), so
            // no table is created. pragma_table_info-guarded so a replay on
            // an already-migrated database is a no-op.
            // Forward-only.
            SchemaMigration{
                92,
                [](Database& conn) -> std::expected<void, Error> {
                    auto exists = Statement::create(
                        conn, "SELECT 1 FROM pragma_table_info('agent_profile') WHERE name = 'harness'");
                    if (!exists)
                    {
                        return std::unexpected(exists.error());
                    }
                    auto has_column = exists->step();
                    if (!has_column)
                    {
                        return std::unexpected(has_column.error());
                    }
                    if (*has_column)
                    {
                        return {};
                    }
                    return conn.execute("ALTER TABLE agent_profile ADD COLUMN harness TEXT;");
                },
            },
            // v92 -> v93 --
            // agent_session gains
            // three nullable TEXT columns: codex_approval_policy /
            // codex_sandbox (the policy a Codex session was launched or
            // respawned with) and codex_cli_version (what its app-server
            // reported). No backfill: no pre-v93 launch recorded them, so
            // every existing row reads NULL (the JSON then shows null, as
            // before). Each ADD COLUMN is pragma_table_info-guarded (
            // v90's loop shape) so a replay on an already-migrated
            // database is a no-op. Forward-only.
            SchemaMigration{
                93,
                [](Database& conn) -> std::expected<void, Error> {
                    static constexpr std::string_view kColumns[] = {"codex_approval_policy", "codex_sandbox", "codex_cli_version"};
                    for (const auto column : kColumns)
                    {
                        auto exists = Statement::create(conn, "SELECT 1 FROM pragma_table_info('agent_session') WHERE name = ?1");
                        if (!exists)
                        {
                            return std::unexpected(exists.error());
                        }
                        if (auto b = exists->bind(1, column); !b)
                        {
                            return std::unexpected(b.error());
                        }
                        auto has_column = exists->step();
                        if (!has_column)
                        {
                            return std::unexpected(has_column.error());
                        }
                        if (*has_column)
                        {
                            continue;
                        }
                        if (auto r = conn.execute("ALTER TABLE agent_session ADD COLUMN " + std::string(column) + " TEXT;"); !r)
                        {
                            return r;
                        }
                    }
                    return {};
                },
            },
            // v93 -> v94 -- endpoint gains
            // server_kind (ollama | llama_server | generic, CHECK-enforced,
            // NOT NULL DEFAULT 'generic'), context_tokens (nullable INTEGER,
            // admin-configured) and last_probe_detail (nullable JSON TEXT);
            // endpoint_protocol is rebuilt with its CHECK widened by
            // 'openai-responses' (SQLite cannot alter a CHECK in place).
            // Backfill, run only when server_kind is added by THIS step so a
            // replay never overwrites an admin's later choice: a row that
            // speaks ollama-native -> 'ollama', every other row stays
            // 'generic'. The protocol rebuild copies every row verbatim and
            // is skipped when the table's DDL already names
            // 'openai-responses' (replay-safe).
            // Forward-only.
            SchemaMigration{
                94,
                [](Database& conn) -> std::expected<void, Error> {
                    const auto has_column = [&](std::string_view name) -> std::expected<bool, Error> {
                        auto stmt = Statement::create(conn, "SELECT 1 FROM pragma_table_info('endpoint') WHERE name = ?1");
                        if (!stmt)
                        {
                            return std::unexpected(stmt.error());
                        }
                        if (auto b = stmt->bind(1, name); !b)
                        {
                            return std::unexpected(b.error());
                        }
                        return stmt->step();
                    };
                    auto had_server_kind = has_column("server_kind");
                    if (!had_server_kind)
                    {
                        return std::unexpected(had_server_kind.error());
                    }
                    if (!*had_server_kind)
                    {
                        if (auto r = conn.execute(
                                "ALTER TABLE endpoint ADD COLUMN server_kind TEXT NOT NULL DEFAULT 'generic' "
                                "CHECK(server_kind IN ('ollama', 'llama_server', 'generic'));");
                            !r)
                        {
                            return r;
                        }
                        if (auto r = conn.execute(
                                "UPDATE endpoint SET server_kind = 'ollama' WHERE endpoint_id IN "
                                "(SELECT endpoint_id FROM endpoint_protocol WHERE protocol = 'ollama-native');");
                            !r)
                        {
                            return r;
                        }
                    }
                    static constexpr std::string_view kColumns[] = {"context_tokens INTEGER", "last_probe_detail TEXT"};
                    for (const auto column : kColumns)
                    {
                        const auto name = column.substr(0, column.find(' '));
                        auto present = has_column(name);
                        if (!present)
                        {
                            return std::unexpected(present.error());
                        }
                        if (*present)
                        {
                            continue;
                        }
                        if (auto r = conn.execute("ALTER TABLE endpoint ADD COLUMN " + std::string(column) + ";"); !r)
                        {
                            return r;
                        }
                    }

                    // Scoped so the read statement is finalised before the DROP below
                    // (an active statement on the table makes DROP TABLE fail "locked").
                    {
                        auto ddl = Statement::create(
                            conn, "SELECT sql FROM sqlite_master WHERE type = 'table' AND name = 'endpoint_protocol'");
                        if (!ddl)
                        {
                            return std::unexpected(ddl.error());
                        }
                        auto ddl_row = ddl->step();
                        if (!ddl_row)
                        {
                            return std::unexpected(ddl_row.error());
                        }
                        if (*ddl_row && std::string(ddl->column_text(0)).find("openai-responses") != std::string::npos)
                        {
                            return {};
                        }
                    }
                    return conn.execute(R"sql(
                        CREATE TABLE endpoint_protocol_new (
                            endpoint_id TEXT NOT NULL REFERENCES endpoint(endpoint_id) ON DELETE CASCADE,
                            protocol    TEXT NOT NULL CHECK(protocol IN ('anthropic-messages', 'openai-chat', 'ollama-native', 'openai-responses')),
                            PRIMARY KEY (endpoint_id, protocol)
                        );
                        INSERT INTO endpoint_protocol_new (endpoint_id, protocol) SELECT endpoint_id, protocol FROM endpoint_protocol;
                        DROP TABLE endpoint_protocol;
                        ALTER TABLE endpoint_protocol_new RENAME TO endpoint_protocol;
                    )sql");
                },
            },
            // v94 -> v95 -- the device_token table (one device per member) +
            // its principal index (DeviceTokenStore.hpp), and three nullable
            // columns a later step writes:
            // agent_session.launched_device_id, mailbox.author_principal_id
            // and mailbox.author_device_id. Purely additive: no backfill,
            // every existing row reads NULL in the new columns. The table and
            // index are IF NOT EXISTS and each ADD COLUMN is
            // pragma_table_info-guarded, so a replay on an already-migrated
            // database is a no-op. Forward-only.
            SchemaMigration{
                95,
                [](Database& conn) -> std::expected<void, Error> {
                    if (auto r = conn.execute(R"sql(
                            CREATE TABLE IF NOT EXISTS device_token (
                                device_id              TEXT PRIMARY KEY,
                                principal_id           INTEGER NOT NULL REFERENCES principal(principal_id),
                                paired_by_principal_id INTEGER NOT NULL REFERENCES principal(principal_id),
                                label                  TEXT NOT NULL,
                                token_sha256           TEXT NOT NULL UNIQUE,
                                scope                  TEXT NOT NULL CHECK(scope IN ('mobile')),
                                created_at             TEXT NOT NULL,
                                expires_at             TEXT NOT NULL,
                                last_used_at           TEXT,
                                last_remote_addr       TEXT,
                                revoked_at             TEXT
                            );
                            CREATE INDEX IF NOT EXISTS device_token_principal_idx ON device_token(principal_id);
                        )sql");
                        !r)
                    {
                        return r;
                    }
                    struct AddedColumn
                    {
                        std::string_view table;
                        std::string_view name;
                        std::string_view type;
                    };
                    static constexpr AddedColumn kColumns[] = {
                        {"agent_session", "launched_device_id", "TEXT"},
                        {"mailbox", "author_principal_id", "INTEGER"},
                        {"mailbox", "author_device_id", "TEXT"},
                    };
                    for (const auto& column : kColumns)
                    {
                        auto exists = Statement::create(conn, "SELECT 1 FROM pragma_table_info(?1) WHERE name = ?2");
                        if (!exists)
                        {
                            return std::unexpected(exists.error());
                        }
                        if (auto b = exists->bind(1, column.table); !b)
                        {
                            return std::unexpected(b.error());
                        }
                        if (auto b = exists->bind(2, column.name); !b)
                        {
                            return std::unexpected(b.error());
                        }
                        auto has_column = exists->step();
                        if (!has_column)
                        {
                            return std::unexpected(has_column.error());
                        }
                        if (*has_column)
                        {
                            continue;
                        }
                        if (auto r = conn.execute("ALTER TABLE " + std::string(column.table) + " ADD COLUMN " + std::string(column.name) + " " +
                                                  std::string(column.type) + ";");
                            !r)
                        {
                            return r;
                        }
                    }
                    return {};
                },
            },
            // v95 -> v96 --
            // agent_permission_request gains updated_input, nullable TEXT:
            // the input a human edited before allowing a Claude tool call
            // (see kSchemaDdl's copy of the table). The v32 migration that
            // created the table stays as it was; this step adds the column on
            // top. No backfill: no pre-v96 decision carried an edit, so every
            // existing row reads NULL ("ran as requested"). pragma_table_info-
            // guarded so a replay on an already-migrated database is a no-op.
            // Forward-only.
            SchemaMigration{
                96,
                [](Database& conn) -> std::expected<void, Error> {
                    auto exists = Statement::create(
                        conn, "SELECT 1 FROM pragma_table_info('agent_permission_request') WHERE name = 'updated_input'");
                    if (!exists)
                    {
                        return std::unexpected(exists.error());
                    }
                    auto has_column = exists->step();
                    if (!has_column)
                    {
                        return std::unexpected(has_column.error());
                    }
                    if (*has_column)
                    {
                        return {};
                    }
                    return conn.execute("ALTER TABLE agent_permission_request ADD COLUMN updated_input TEXT;");
                },
            },
            // v96 -> v97 --
            // gate_attestation gains `scope` ('full' | 'web', NOT NULL
            // DEFAULT 'full') and `base_sha` (nullable TEXT): see kSchemaDdl's
            // copy of the table. Every pre-v97 row was a full-suite gate, so
            // the DEFAULT is the backfill -- each one reads 'full', base_sha
            // NULL. Each column is pragma_table_info-guarded on its own, so a
            // replay on an already-migrated database is a no-op.
            // The v76 rung that created the table stays as it was
            // (a replay from below v76 creates the old shape, then this rung
            // adds the columns). Forward-only.
            SchemaMigration{
                97,
                [](Database& conn) -> std::expected<void, Error> {
                    struct AddedColumn
                    {
                        std::string_view name;
                        std::string_view definition;
                    };
                    static constexpr AddedColumn kColumns[] = {
                        {"scope", "TEXT NOT NULL DEFAULT 'full' CHECK(scope IN ('full','web'))"},
                        {"base_sha", "TEXT"},
                    };
                    for (const auto& column : kColumns)
                    {
                        auto exists = Statement::create(conn, "SELECT 1 FROM pragma_table_info('gate_attestation') WHERE name = ?1");
                        if (!exists)
                        {
                            return std::unexpected(exists.error());
                        }
                        if (auto b = exists->bind(1, column.name); !b)
                        {
                            return std::unexpected(b.error());
                        }
                        auto has_column = exists->step();
                        if (!has_column)
                        {
                            return std::unexpected(has_column.error());
                        }
                        if (*has_column)
                        {
                            continue;
                        }
                        if (auto r = conn.execute("ALTER TABLE gate_attestation ADD COLUMN " + std::string(column.name) + " " +
                                                  std::string(column.definition) + ";");
                            !r)
                        {
                            return r;
                        }
                    }
                    return {};
                },
            },
            // v97 -> v98 --
            // the role_policy / role_policy_revision / execution_variant /
            // execution_variant_revision / legacy_role_alias tables
            // (RolePolicySchema.hpp), the agent_session launch-binding
            // columns and task.preferred_variant, then ONE policy + ONE
            // default variant per existing agent_profile and the FROZEN
            // legacy_role_alias for each (RolePolicyStore.cpp's
            // seed_policies_from_profiles). Existing agent_session rows are
            // never touched: their NULL binding resolves through the alias.
            // Policy keys: "Chief"/"Overseer"/"Verifier" (exact names) get
            // the reserved code-table keys; every other name its slug,
            // suffixed past any reserved key, so no profile gains a right.
            // IF NOT EXISTS DDL, pragma_table_info-guarded ALTERs and an
            // already-mirrored profile skipped: replay-safe.
            SchemaMigration{
                98,
                [](Database& conn) -> std::expected<void, Error> {
                    if (auto r = conn.execute(std::string(kRolePolicyDdl)); !r)
                    {
                        return r;
                    }
                    struct AddedColumn
                    {
                        std::string_view table;
                        std::string_view name;
                        std::string_view type;
                    };
                    static constexpr AddedColumn kColumns[] = {
                        {"agent_session", "policy_id", "TEXT"},
                        {"agent_session", "policy_revision", "INTEGER"},
                        {"agent_session", "variant_id", "TEXT"},
                        {"agent_session", "variant_revision", "INTEGER"},
                        {"agent_session", "selected_by", "TEXT"},
                        {"task", "preferred_variant", "TEXT"},
                    };
                    for (const auto& column : kColumns)
                    {
                        auto exists = Statement::create(conn, "SELECT 1 FROM pragma_table_info(?1) WHERE name = ?2");
                        if (!exists)
                        {
                            return std::unexpected(exists.error());
                        }
                        if (auto b = exists->bind(1, column.table); !b)
                        {
                            return std::unexpected(b.error());
                        }
                        if (auto b = exists->bind(2, column.name); !b)
                        {
                            return std::unexpected(b.error());
                        }
                        auto has_column = exists->step();
                        if (!has_column)
                        {
                            return std::unexpected(has_column.error());
                        }
                        if (*has_column)
                        {
                            continue;
                        }
                        if (auto r = conn.execute("ALTER TABLE " + std::string(column.table) + " ADD COLUMN " + std::string(column.name) + " " +
                                                  std::string(column.type) + ";");
                            !r)
                        {
                            return r;
                        }
                    }
                    return seed_policies_from_profiles(conn);
                },
            },
            // v98 -> v99 --
            // file_state.line_count, nullable INTEGER
            // (see kSchemaDdl's copy). No backfill here: the old content
            // is not read by a migration; index_file fills the column on
            // every (re)index and index_directory re-indexes every walked
            // file, so existing rows fill on the next directory index, and
            // the API reports NULL (never 0) until then. pragma_table_info
            // guarded, so a replay is a no-op.
            SchemaMigration{
                99,
                [](Database& conn) -> std::expected<void, Error> {
                    auto exists = Statement::create(conn, "SELECT 1 FROM pragma_table_info('file_state') WHERE name = 'line_count'");
                    if (!exists)
                    {
                        return std::unexpected(exists.error());
                    }
                    auto has_column = exists->step();
                    if (!has_column)
                    {
                        return std::unexpected(has_column.error());
                    }
                    if (*has_column)
                    {
                        return {};
                    }
                    return conn.execute("ALTER TABLE file_state ADD COLUMN line_count INTEGER;");
                },
            },
            // v99 -> v100 --
            // message_thread_read + its principal index (see
            // kMessageThreadReadDdl), then the backfill "already read stays
            // read, for everyone who can see it": for each thread with at
            // least one agent_to_user row whose read_at is set, read_through =
            // MAX(created) of those rows, one row per principal that is not
            // revoked and is an admin or a workspace_member of the thread's
            // workspace (an admin who is also a member gets one row). A thread
            // with nothing read gets no row = unread for everyone, exactly as
            // before. user_to_agent rows never count; mailbox and
            // message_thread are not written. Guarded on sqlite_master: if the
            // table already exists the step does nothing at all, so a replay
            // keeps every watermark advanced since and never backfills a
            // member who joined after v100. Forward-only.
            SchemaMigration{
                100,
                [](Database& conn) -> std::expected<void, Error> {
                    auto exists = Statement::create(conn, "SELECT 1 FROM sqlite_master WHERE type = 'table' AND name = 'message_thread_read'");
                    if (!exists)
                    {
                        return std::unexpected(exists.error());
                    }
                    auto has_table = exists->step();
                    if (!has_table)
                    {
                        return std::unexpected(has_table.error());
                    }
                    if (*has_table)
                    {
                        return {};
                    }
                    if (auto r = conn.execute(std::string(kMessageThreadReadDdl)); !r)
                    {
                        return r;
                    }
                    return conn.execute(R"sql(
                        INSERT OR IGNORE INTO message_thread_read (thread_id, principal_id, read_through)
                        SELECT r.thread_id, p.principal_id, r.read_through
                        FROM (SELECT m.thread_id AS thread_id, t.workspace_id AS workspace_id, MAX(m.created) AS read_through
                              FROM mailbox m
                              JOIN message_thread t ON t.thread_id = m.thread_id
                              WHERE m.direction = 'agent_to_user' AND m.read_at IS NOT NULL
                              GROUP BY m.thread_id, t.workspace_id) r
                        JOIN principal p
                          ON p.revoked_at IS NULL
                         AND (p.is_admin = 1
                              OR EXISTS (SELECT 1 FROM workspace_member wm
                                         WHERE wm.workspace_id = r.workspace_id AND wm.principal_id = p.principal_id));
                    )sql");
                },
            },
            // v100 -> v101 -- goals become releases. Three table rebuilds (SQLite
            // cannot ALTER a CHECK) and three new tables, all from the shared
            // DDL constants above (kGoalDdl ... kChangeDdl):
            //   goal              + tag/release_note/released_sha/frozen_at,
            //                       status CHECK gains 'frozen';
            //   goal_stage        status CHECK becomes planned|open|passed,
            //                       + opened_at/passed_at; rows mapped
            //                       current -> open, reached -> passed
            //                       (passed_at = closed_at, the moment it
            //                       was reached; opened_at stays NULL -- no
            //                       record of it exists); a 'dropped' stage
            //                       makes the step FAIL naming the row,
            //                       nothing is silently coerced;
            //   work_edit_history entity_kind CHECK gains 'goal','stage';
            //   goal_gate / review / change arrive, and every existing goal
            //   gets its 4 release gates, every stage its 3 stage gates
            //   (kGoalGateBackfillSql, INSERT OR IGNORE).
            //
            // FOREIGN KEYS: goal is the parent of plan.goal_id, task.goal_id,
            // goal_stage.goal_id (and goal_gate.goal_id); goal_stage of
            // plan.stage_id/task.stage_id. With foreign_keys=ON (ensure_schema
            // sets it, and it cannot be switched off inside this step's
            // transaction) a DROP TABLE runs an implicit DELETE that FAILS on
            // any referencing row (the v6 comment's
            // "DROP TABLE is exempt" holds only for an unreferenced parent).
            // So the rebuild is: PRAGMA defer_foreign_keys=ON (resets itself
            // at COMMIT), copy the old rows (rowid included) to a TEMP table,
            // DROP the old table (each orphaned child row counts one deferred
            // violation), CREATE the table under its REAL name from the
            // shared DDL, re-INSERT the rows (each re-found child decrements
            // the count). COMMIT refuses unless the count is back to zero, so
            // a lost parent row cannot slip through. The children's
            // REFERENCES goal(...)/goal_stage(...) text never changes: the
            // name never changes. Explicit column lists on both sides (the
            // v72 lesson); rowid is carried over (WorkStore orders the
            // attestation stream by rowid as a tiebreaker).
            //
            // Replay-safe: each rebuild runs only while its
            // table is still in the old shape (goal without frozen_at,
            // goal_stage without passed_at, work_edit_history without 'stage'
            // in its CHECK) -- the ladder tests rewind single tables; the new
            // tables are IF NOT EXISTS and the backfill INSERT OR IGNORE, so
            // a replay over a v101 database changes nothing.
            SchemaMigration{
                101,
                [](Database& conn) -> std::expected<void, Error> {
                    bool goal_is_v101 = false;
                    bool stage_is_v101 = false;
                    bool history_is_v101 = false;
                    // Scoped so the statement is finalized before any DDL.
                    {
                        auto shape = Statement::create(
                            conn,
                            "SELECT (SELECT COUNT(*) FROM pragma_table_info('goal') WHERE name = 'frozen_at'), "
                            "(SELECT COUNT(*) FROM pragma_table_info('goal_stage') WHERE name = 'passed_at'), "
                            "(SELECT COUNT(*) FROM sqlite_master WHERE type = 'table' AND name = 'work_edit_history' "
                            "AND sql LIKE '%''stage''%')");
                        if (!shape)
                        {
                            return std::unexpected(shape.error());
                        }
                        auto row = shape->step();
                        if (!row)
                        {
                            return std::unexpected(row.error());
                        }
                        goal_is_v101 = *row && shape->column_int64(0) == 1;
                        stage_is_v101 = *row && shape->column_int64(1) == 1;
                        history_is_v101 = *row && shape->column_int64(2) == 1;
                    }

                    if (!stage_is_v101)
                    {
                        std::int64_t dropped_count = 0;
                        std::string dropped_rows;
                        {
                            auto dropped = Statement::create(
                                conn,
                                "SELECT (SELECT COUNT(*) FROM goal_stage WHERE status = 'dropped'), "
                                "(SELECT group_concat(label, '; ') FROM (SELECT stage_id || ' \"' || title || '\" (goal ' || goal_id || ')' "
                                "AS label FROM goal_stage WHERE status = 'dropped' ORDER BY stage_id LIMIT 20))");
                            if (!dropped)
                            {
                                return std::unexpected(dropped.error());
                            }
                            auto row = dropped->step();
                            if (!row)
                            {
                                return std::unexpected(row.error());
                            }
                            if (*row)
                            {
                                dropped_count = dropped->column_int64(0);
                                dropped_rows = dropped->column_text(1);
                            }
                        }
                        if (dropped_count > 0)
                        {
                            return std::unexpected(Error{
                                .code = 0,
                                .message = "schema v101: refusing to migrate goal_stage: " + std::to_string(dropped_count) +
                                           " stage row(s) have status 'dropped', which the v101 stage lifecycle "
                                           "(planned|open|passed) has no word for, and nothing is coerced silently: " +
                                           dropped_rows +
                                           ". Resolve each of them (set it 'planned', or move its plans/tasks off it and delete "
                                           "it) on the current binary, then upgrade. The database is unchanged (still v100)."});
                        }
                    }

                    std::string sql;
                    if (!goal_is_v101 || !stage_is_v101)
                    {
                        sql += "PRAGMA defer_foreign_keys = ON;\n";
                    }
                    if (!stage_is_v101)
                    {
                        sql += "CREATE TEMP TABLE goal_stage_v101_copy AS SELECT rowid AS old_rowid, * FROM goal_stage;\n"
                               "DROP TABLE goal_stage;\n";
                    }
                    if (!goal_is_v101)
                    {
                        sql += "CREATE TEMP TABLE goal_v101_copy AS SELECT rowid AS old_rowid, * FROM goal;\n"
                               "DROP TABLE goal;\n";
                        sql += kGoalDdl;
                        sql += "INSERT INTO goal (rowid, goal_id, workspace_id, title, summary, status, ordinal, author_id, created_at, "
                               "updated_at, closed_at, close_note) "
                               "SELECT old_rowid, goal_id, workspace_id, title, summary, status, ordinal, author_id, created_at, "
                               "updated_at, closed_at, close_note FROM temp.goal_v101_copy;\n"
                               "DROP TABLE temp.goal_v101_copy;\n";
                    }
                    if (!stage_is_v101)
                    {
                        sql += kGoalStageDdl;
                        sql += "INSERT INTO goal_stage (rowid, stage_id, goal_id, title, ordinal, status, author_id, created_at, "
                               "updated_at, closed_at, close_note, opened_at, passed_at) "
                               "SELECT old_rowid, stage_id, goal_id, title, ordinal, "
                               "CASE status WHEN 'current' THEN 'open' WHEN 'reached' THEN 'passed' ELSE status END, "
                               "author_id, created_at, updated_at, closed_at, close_note, NULL, "
                               "CASE WHEN status = 'reached' THEN closed_at END FROM temp.goal_stage_v101_copy;\n"
                               "DROP TABLE temp.goal_stage_v101_copy;\n";
                    }
                    if (!history_is_v101)
                    {
                        sql += "CREATE TEMP TABLE work_edit_history_v101_copy AS SELECT rowid AS old_rowid, * FROM work_edit_history;\n"
                               "DROP TABLE work_edit_history;\n";
                        sql += kWorkEditHistoryDdl;
                        sql += "INSERT INTO work_edit_history (rowid, history_id, entity_kind, entity_id, field_name, old_value, "
                               "edited_by, edited_at, reason) "
                               "SELECT old_rowid, history_id, entity_kind, entity_id, field_name, old_value, edited_by, edited_at, "
                               "reason FROM temp.work_edit_history_v101_copy;\n"
                               "DROP TABLE temp.work_edit_history_v101_copy;\n";
                    }
                    sql += kGoalGateDdl;
                    sql += kReviewDdl;
                    sql += kChangeDdl;
                    sql += kGoalGateBackfillSql;
                    return conn.execute(sql);
                },
            },
            // v101 -> v102 --
            // channel / channel_member / channel_post / channel_mention /
            // channel_attachment / message_thread_participant arrive from the
            // shared DDL constants (kInboxChannelsDdl). Nothing is ALTERed;
            // mailbox and message_thread are only read, by the participant
            // backfill (kThreadParticipantBackfillSql: repliers 'reply', then
            // every non-revoked admin 'backfill'). Replay-safe:
            // the backfill runs only when this step is the one
            // creating message_thread_participant (sqlite_master guard), so a
            // replay never re-adds a participant removed since nor hands a
            // later admin a 'backfill' row; every CREATE is IF NOT EXISTS, so
            // a replay over a v102 database changes nothing. Set-based, two
            // INSERT..SELECT statements, inside the step's own transaction
            // (apply_migrations). Forward-only.
            SchemaMigration{
                102,
                [](Database& conn) -> std::expected<void, Error> {
                    bool has_participant_table = false;
                    // Scoped so the statement is finalized before any DDL.
                    {
                        auto exists = Statement::create(
                            conn, "SELECT 1 FROM sqlite_master WHERE type = 'table' AND name = 'message_thread_participant'");
                        if (!exists)
                        {
                            return std::unexpected(exists.error());
                        }
                        auto row = exists->step();
                        if (!row)
                        {
                            return std::unexpected(row.error());
                        }
                        has_participant_table = *row;
                    }
                    std::string sql;
                    for (const std::string_view ddl : kInboxChannelsDdl)
                    {
                        sql += ddl;
                    }
                    if (!has_participant_table)
                    {
                        sql += kThreadParticipantBackfillSql;
                    }
                    return conn.execute(sql);
                },
            },
            // v102 -> v103 --
            // agent_session.scope_repo_id, nullable INTEGER, through the
            // SAME string the fresh-create path runs
            // (kAgentSessionScopeRepoColumnDdl). Purely additive: no
            // backfill, no data rewrite, every existing row reads NULL
            // (workspace-only scope -- the honest reading of a launch that
            // recorded none). pragma_table_info-guarded, so a replay over a
            // v103 database is a no-op. Forward-only.
            SchemaMigration{
                103,
                [](Database& conn) -> std::expected<void, Error> {
                    auto exists = Statement::create(conn, "SELECT 1 FROM pragma_table_info('agent_session') WHERE name = 'scope_repo_id'");
                    if (!exists)
                    {
                        return std::unexpected(exists.error());
                    }
                    auto has_column = exists->step();
                    if (!has_column)
                    {
                        return std::unexpected(has_column.error());
                    }
                    if (*has_column)
                    {
                        return {};
                    }
                    return conn.execute(std::string(kAgentSessionScopeRepoColumnDdl));
                },
            },
            // v103 -> v104 -- the six agent_session rotation-attempt
            // columns through the SAME strings the fresh-create path runs
            // (kAgentSessionRotationAttemptColumns). Purely additive, no
            // backfill; each column pragma_table_info-guarded, so a replay
            // (or a half-applied step) is a no-op for the ones present.
            SchemaMigration{
                104,
                [](Database& conn) -> std::expected<void, Error> {
                    for (const auto& column : kAgentSessionRotationAttemptColumns)
                    {
                        auto exists = Statement::create(conn, "SELECT 1 FROM pragma_table_info('agent_session') WHERE name = ?");
                        if (!exists)
                        {
                            return std::unexpected(exists.error());
                        }
                        if (auto bound = exists->bind(1, column.name); !bound)
                        {
                            return std::unexpected(bound.error());
                        }
                        auto has_column = exists->step();
                        if (!has_column)
                        {
                            return std::unexpected(has_column.error());
                        }
                        if (*has_column)
                        {
                            continue;
                        }
                        if (auto added = conn.execute(std::string(column.ddl)); !added)
                        {
                            return added;
                        }
                    }
                    return {};
                },
            },
            // v104 -> v105 (STAGE-
            // EDITOR) -- goal_stage.body, nullable TEXT, through the SAME
            // string the fresh-create path runs (kGoalStageBodyColumnDdl).
            // Purely additive: no backfill, every existing stage reads NULL
            // (no scope written). pragma_table_info-guarded, so a replay
            // over a v105 database is a no-op. Forward-only.
            SchemaMigration{
                105,
                [](Database& conn) -> std::expected<void, Error> {
                    auto exists = Statement::create(conn, "SELECT 1 FROM pragma_table_info('goal_stage') WHERE name = 'body'");
                    if (!exists)
                    {
                        return std::unexpected(exists.error());
                    }
                    auto has_column = exists->step();
                    if (!has_column)
                    {
                        return std::unexpected(has_column.error());
                    }
                    if (*has_column)
                    {
                        return {};
                    }
                    return conn.execute(std::string(kGoalStageBodyColumnDdl));
                },
            },
            // v105 -> v106 (INBOX-
            // ATTACHMENTS) -- thread_attachment,
            // through the SAME string the fresh-create path runs
            // (kThreadAttachmentDdl). Purely additive, no backfill; IF NOT
            // EXISTS, so a replay over a v106 database is a no-op. Forward-only.
            SchemaMigration{
                106,
                [](Database& conn) -> std::expected<void, Error> { return conn.execute(std::string(kThreadAttachmentDdl)); },
            },
            // v106 -> v107 --
            // role_policy_ref, the role -> policy reference,
            // through the SAME string the fresh-create path runs
            // (kRolePolicyRefDdl). Empty on arrival: no row = the role's own
            // policy, so every existing role keeps exactly its policy and
            // every policy/revision row is untouched. IF NOT EXISTS, so a
            // replay over a v107 database is a no-op. Forward-only.
            SchemaMigration{
                107,
                [](Database& conn) -> std::expected<void, Error> { return conn.execute(std::string(kRolePolicyRefDdl)); },
            },
            // v107 -> v108 --
            // reap_run, the reap thread's run log, through the
            // SAME string the fresh-create path runs (kReapRunDdl). Empty on
            // arrival (no run was ever recorded before); IF NOT EXISTS, so a
            // replay over a v108 database is a no-op. Forward-only.
            SchemaMigration{
                108,
                [](Database& conn) -> std::expected<void, Error> { return conn.execute(std::string(kReapRunDdl)); },
            },
            // v108 -> v109 -- gate_attestation's scope CHECK becomes
            // ('full','web','lane'). STRICT and a column CHECK: ALTER cannot
            // widen it, so the table is rebuilt the v101 way --
            // defer_foreign_keys ON (nothing references gate_attestation
            // today; kept so a future child table cannot make the DROP fail
            // mid-step), the old rows (rowid included) to a TEMP copy, DROP
            // (takes both indexes with it), CREATE table + indexes from
            // kGateAttestationDdl (the fresh-create string), re-INSERT with
            // explicit column lists on both sides, DROP the copy. Every row
            // keeps every value and its rowid (the newest-first tiebreaker).
            // Replay-safe: the rebuild runs only while the
            // stored table SQL has no 'lane' in it, so a replay over a v109
            // database changes nothing. A database whose v76 table the v97
            // ALTERs widened and a fresh-created one both come out with the
            // fresh-create SQL text. Forward-only.
            SchemaMigration{
                109,
                [](Database& conn) -> std::expected<void, Error> {
                    bool has_table = false;
                    bool has_lane = false;
                    // Scoped so the statement is finalized before any DDL.
                    {
                        auto shape = Statement::create(conn,
                            "SELECT COUNT(*), COALESCE(SUM(sql LIKE '%''lane''%'), 0) FROM sqlite_master "
                            "WHERE type = 'table' AND name = 'gate_attestation'");
                        if (!shape)
                        {
                            return std::unexpected(shape.error());
                        }
                        auto row = shape->step();
                        if (!row)
                        {
                            return std::unexpected(row.error());
                        }
                        has_table = *row && shape->column_int64(0) == 1;
                        has_lane = *row && shape->column_int64(1) == 1;
                    }
                    if (!has_table)
                    {
                        return conn.execute(std::string(kGateAttestationDdl)); // v76 always creates it; defensive only
                    }
                    if (has_lane)
                    {
                        return {};
                    }
                    std::string sql = "PRAGMA defer_foreign_keys = ON;\n"
                                      "CREATE TEMP TABLE gate_attestation_v109_copy AS SELECT rowid AS old_rowid, attestation_id, session_id, "
                                      "commit_sha, source, log_path, cases_total, cases_failed, repo_id, build_job_id, created_at, scope, base_sha "
                                      "FROM gate_attestation;\n"
                                      "DROP TABLE gate_attestation;\n";
                    sql += kGateAttestationDdl;
                    sql += "INSERT INTO gate_attestation (rowid, attestation_id, session_id, commit_sha, source, log_path, cases_total, "
                           "cases_failed, repo_id, build_job_id, created_at, scope, base_sha) "
                           "SELECT old_rowid, attestation_id, session_id, commit_sha, source, log_path, cases_total, cases_failed, repo_id, "
                           "build_job_id, created_at, scope, base_sha FROM temp.gate_attestation_v109_copy ORDER BY old_rowid;\n"
                           "DROP TABLE temp.gate_attestation_v109_copy;\n";
                    return conn.execute(sql);
                },
            },
            // v109 -> v110 -- the five agent_session host columns
            // through the SAME strings the fresh-create path runs
            // (kAgentSessionHostColumns). Purely additive, no backfill (every
            // existing row is a stdio row); each column pragma_table_info-
            // guarded, so a replay (or a half-applied step) is a no-op for
            // the ones present. Forward-only.
            SchemaMigration{
                110,
                [](Database& conn) -> std::expected<void, Error> {
                    for (const auto& column : kAgentSessionHostColumns)
                    {
                        auto exists = Statement::create(conn, "SELECT 1 FROM pragma_table_info('agent_session') WHERE name = ?");
                        if (!exists)
                        {
                            return std::unexpected(exists.error());
                        }
                        if (auto bound = exists->bind(1, column.name); !bound)
                        {
                            return std::unexpected(bound.error());
                        }
                        auto has_column = exists->step();
                        if (!has_column)
                        {
                            return std::unexpected(has_column.error());
                        }
                        if (*has_column)
                        {
                            continue;
                        }
                        if (auto added = conn.execute(std::string(column.ddl)); !added)
                        {
                            return added;
                        }
                    }
                    return {};
                },
            },
            // v110 -> v111 --
            // test_case_ingest / test_case_text /
            // test_case_result + the test_case_history view through the SAME
            // string the fresh-create path runs (kTestCaseHistoryDdl). Empty
            // on arrival (no backfill); IF NOT EXISTS throughout, so a replay
            // over a v111 database is a no-op. Forward-only.
            SchemaMigration{
                111,
                [](Database& conn) -> std::expected<void, Error> { return conn.execute(std::string(kTestCaseHistoryDdl)); },
            },
            // v111 -> v112 -- (1) the five model-host columns on runner
            // and endpoint through the SAME ALTER strings the fresh-create
            // path runs (kModelHostChannelColumns), each pragma_table_info-
            // guarded; (2) runner_command's kind CHECK widened by
            // 'model_apply'/'model_stop': a column CHECK, so the table is
            // rebuilt the v109 way -- defer_foreign_keys ON (nothing
            // references runner_command; kept so a future child cannot make
            // the DROP fail mid-step), every row to a TEMP copy, DROP (takes
            // the index), CREATE table + index from kRunnerCommandDdl (the
            // fresh-create string), re-INSERT with explicit column lists,
            // DROP the copy. Every row keeps every value and its command_id
            // (the rowid: FIFO order, delivered/undelivered state kept).
            // Replay-safe: the rebuild runs only while the stored table SQL
            // has no 'model_apply' in it, the ALTERs only for a missing
            // column, so a replay over a v112 database changes nothing.
            // Forward-only.
            SchemaMigration{
                112,
                [](Database& conn) -> std::expected<void, Error> {
                    for (const auto& column : kModelHostChannelColumns)
                    {
                        bool present = false;
                        {
                            auto exists = Statement::create(conn, "SELECT 1 FROM pragma_table_info(?) WHERE name = ?");
                            if (!exists)
                            {
                                return std::unexpected(exists.error());
                            }
                            if (auto bound = exists->bind(1, column.table); !bound)
                            {
                                return std::unexpected(bound.error());
                            }
                            if (auto bound = exists->bind(2, column.name); !bound)
                            {
                                return std::unexpected(bound.error());
                            }
                            auto has_column = exists->step();
                            if (!has_column)
                            {
                                return std::unexpected(has_column.error());
                            }
                            present = *has_column;
                        }
                        if (present)
                        {
                            continue;
                        }
                        if (auto added = conn.execute(std::string(column.ddl)); !added)
                        {
                            return added;
                        }
                    }

                    bool has_table = false;
                    bool widened = false;
                    // Scoped so the statement is finalized before any DDL.
                    {
                        auto shape = Statement::create(conn,
                            "SELECT COUNT(*), COALESCE(SUM(sql LIKE '%''model_apply''%'), 0) FROM sqlite_master "
                            "WHERE type = 'table' AND name = 'runner_command'");
                        if (!shape)
                        {
                            return std::unexpected(shape.error());
                        }
                        auto row = shape->step();
                        if (!row)
                        {
                            return std::unexpected(row.error());
                        }
                        has_table = *row && shape->column_int64(0) == 1;
                        widened = *row && shape->column_int64(1) == 1;
                    }
                    if (!has_table)
                    {
                        return conn.execute(std::string(kRunnerCommandDdl)); // v45 always creates it; defensive only
                    }
                    if (widened)
                    {
                        return {};
                    }
                    std::string sql = "PRAGMA defer_foreign_keys = ON;\n"
                                      "CREATE TEMP TABLE runner_command_v112_copy AS SELECT command_id, runner_id, kind, payload, created_at, "
                                      "delivered_at FROM runner_command;\n"
                                      "DROP TABLE runner_command;\n";
                    sql += kRunnerCommandDdl;
                    sql += "INSERT INTO runner_command (command_id, runner_id, kind, payload, created_at, delivered_at) "
                           "SELECT command_id, runner_id, kind, payload, created_at, delivered_at FROM temp.runner_command_v112_copy "
                           "ORDER BY command_id;\n"
                           "DROP TABLE temp.runner_command_v112_copy;\n";
                    return conn.execute(sql);
                },
            },
            // v112 -> v113 --
            // brief + brief_revision through the SAME
            // string the fresh-create path runs (kBriefRevisionDdl). Empty on
            // arrival (no backfill); IF NOT EXISTS throughout, so a replay
            // over a v113 database is a no-op. Forward-only.
            SchemaMigration{
                113,
                [](Database& conn) -> std::expected<void, Error> { return conn.execute(std::string(kBriefRevisionDdl)); },
            },
            // v113 -> v114 --
            // agent_session.prompt_resolution through the
            // SAME string the fresh-create path runs
            // (kAgentSessionPromptResolutionColumnDdl). Purely additive: every
            // existing row reads NULL (respawn derives live). pragma_table_info-
            // guarded, so a replay over a v114 database is a no-op. Forward-only.
            SchemaMigration{
                114,
                [](Database& conn) -> std::expected<void, Error> {
                    auto exists = Statement::create(conn, "SELECT 1 FROM pragma_table_info('agent_session') WHERE name = 'prompt_resolution'");
                    if (!exists)
                    {
                        return std::unexpected(exists.error());
                    }
                    auto has_column = exists->step();
                    if (!has_column)
                    {
                        return std::unexpected(has_column.error());
                    }
                    if (*has_column)
                    {
                        return {};
                    }
                    return conn.execute(std::string(kAgentSessionPromptResolutionColumnDdl));
                },
            },
            // v114 -> v115 -- memory_retention + memory_tombstone
            // through the SAME string the fresh-create path runs
            // (kMemoryRetentionDdl), then backfill_memory_retention: every
            // already-superseded memory's retention clock starts now. IF NOT
            // EXISTS + ON CONFLICT DO NOTHING, so a replay is a no-op.
            // Forward-only.
            SchemaMigration{
                115,
                [](Database& conn) -> std::expected<void, Error> {
                    if (auto r = conn.execute(std::string(kMemoryRetentionDdl)); !r)
                    {
                        return r;
                    }
                    return backfill_memory_retention(conn);
                },
            },
            // v115 -> v116
            // -- endpoint.runtime_json through the SAME string the fresh-create
            // path runs (kEndpointRuntimeColumnDdl). Purely additive: every
            // existing row reads NULL. pragma_table_info-guarded, so a replay
            // over a v116 database is a no-op. Forward-only.
            SchemaMigration{
                116,
                [](Database& conn) -> std::expected<void, Error> {
                    auto exists = Statement::create(conn, "SELECT 1 FROM pragma_table_info('endpoint') WHERE name = 'runtime_json'");
                    if (!exists)
                    {
                        return std::unexpected(exists.error());
                    }
                    auto has_column = exists->step();
                    if (!has_column)
                    {
                        return std::unexpected(has_column.error());
                    }
                    if (*has_column)
                    {
                        return {};
                    }
                    return conn.execute(std::string(kEndpointRuntimeColumnDdl));
                },
            },
            // v116 -> v117
            // -- endpoint.label unique per instance, case-insensitive after
            // trim: existing duplicates are renamed " (2)", " (3)", ... in
            // (created_at, endpoint_id) order (each rename logged), then the
            // UNIQUE index (kEndpointLabelUniqueDdl) is built. A replay is a
            // no-op (nothing to rename; IF NOT EXISTS). Forward-only.
            SchemaMigration{
                117,
                [](Database& conn) -> std::expected<void, Error> {
                    if (auto r = dedupe_endpoint_labels(conn); !r)
                    {
                        return r;
                    }
                    return conn.execute(std::string(kEndpointLabelUniqueDdl));
                },
            },
            // v117 -> v118
            // -- the policy mask widened by kPolicyCapLaunchMetered (code only:
            // no policy row changes, every bit stays 0) and
            // agent_session.metered_grant through the SAME string the
            // fresh-create path runs (kAgentSessionMeteredGrantColumnDdl).
            // Every existing row reads NULL (not metered). pragma_table_info-
            // guarded, so a replay over a v118 database is a no-op. Forward-only.
            SchemaMigration{
                118,
                [](Database& conn) -> std::expected<void, Error> {
                    auto exists = Statement::create(conn, "SELECT 1 FROM pragma_table_info('agent_session') WHERE name = 'metered_grant'");
                    if (!exists)
                    {
                        return std::unexpected(exists.error());
                    }
                    auto has_column = exists->step();
                    if (!has_column)
                    {
                        return std::unexpected(has_column.error());
                    }
                    if (*has_column)
                    {
                        return {};
                    }
                    return conn.execute(std::string(kAgentSessionMeteredGrantColumnDdl));
                },
            },
            SchemaMigration{
                119,
                [](Database& conn) -> std::expected<void, Error> {
                    auto exists = Statement::create(conn, "SELECT 1 FROM pragma_table_info('endpoint') WHERE name = 'daily_token_budget'");
                    if (!exists) return std::unexpected(exists.error());
                    auto has_column = exists->step();
                    if (!has_column) return std::unexpected(has_column.error());
                    if (*has_column) return {};
                    return conn.execute(std::string(kEndpointDailyBudgetColumnDdl));
                },
            },
            // v119 -> v120 -- runner_command's kind CHECK widened by
            // 'model_pull', 'model_serve', 'store_set': the v112 rebuild again
            // (TEMP copy, DROP, CREATE from kRunnerCommandDdl -- the
            // fresh-create string -- re-INSERT with explicit columns in
            // command_id order, DROP the copy) under defer_foreign_keys. Every
            // row keeps every value and its command_id. Replay-safe: runs only
            // while the stored table SQL has no 'store_set' in it. A v111
            // database reaches the widened CHECK already at v112 (same
            // string), so this step is then a no-op too. Forward-only.
            SchemaMigration{
                120,
                [](Database& conn) -> std::expected<void, Error> {
                    bool has_table = false;
                    bool widened = false;
                    // Scoped so the statement is finalized before any DDL.
                    {
                        auto shape = Statement::create(conn,
                            "SELECT COUNT(*), COALESCE(SUM(sql LIKE '%''store_set''%'), 0) FROM sqlite_master "
                            "WHERE type = 'table' AND name = 'runner_command'");
                        if (!shape)
                        {
                            return std::unexpected(shape.error());
                        }
                        auto row = shape->step();
                        if (!row)
                        {
                            return std::unexpected(row.error());
                        }
                        has_table = *row && shape->column_int64(0) == 1;
                        widened = *row && shape->column_int64(1) == 1;
                    }
                    if (!has_table)
                    {
                        return conn.execute(std::string(kRunnerCommandDdl)); // v45 always creates it; defensive only
                    }
                    if (widened)
                    {
                        return {};
                    }
                    std::string sql = "PRAGMA defer_foreign_keys = ON;\n"
                                      "CREATE TEMP TABLE runner_command_v120_copy AS SELECT command_id, runner_id, kind, payload, created_at, "
                                      "delivered_at FROM runner_command;\n"
                                      "DROP TABLE runner_command;\n";
                    sql += kRunnerCommandDdl;
                    sql += "INSERT INTO runner_command (command_id, runner_id, kind, payload, created_at, delivered_at) "
                           "SELECT command_id, runner_id, kind, payload, created_at, delivered_at FROM temp.runner_command_v120_copy "
                           "ORDER BY command_id;\n"
                           "DROP TABLE temp.runner_command_v120_copy;\n";
                    return conn.execute(sql);
                },
            },
            // v120 -> v121 --
            // role_policy_proposal through the SAME
            // string the fresh-create path runs (kRolePolicyProposalDdl, empty
            // on arrival, IF NOT EXISTS), and role_policy_revision.change_source
            // / change_note through the SAME ALTER strings
            // (kRolePolicyRevisionHistoryColumns), each pragma_table_info-
            // guarded. No backfill: older revisions read NULL. A replay over a
            // v121 database is a no-op. Forward-only.
            SchemaMigration{
                121,
                [](Database& conn) -> std::expected<void, Error> {
                    if (auto r = conn.execute(std::string(kRolePolicyProposalDdl)); !r)
                    {
                        return r;
                    }
                    for (const auto& column : kRolePolicyRevisionHistoryColumns)
                    {
                        bool present = false;
                        {
                            auto exists = Statement::create(conn, "SELECT 1 FROM pragma_table_info('role_policy_revision') WHERE name = ?");
                            if (!exists)
                            {
                                return std::unexpected(exists.error());
                            }
                            if (auto bound = exists->bind(1, column.name); !bound)
                            {
                                return std::unexpected(bound.error());
                            }
                            auto has_column = exists->step();
                            if (!has_column)
                            {
                                return std::unexpected(has_column.error());
                            }
                            present = *has_column;
                        }
                        if (present)
                        {
                            continue;
                        }
                        if (auto added = conn.execute(std::string(column.ddl)); !added)
                        {
                            return added;
                        }
                    }
                    return {};
                },
            },
            // v121 -> v122 --
            // channel_member.added_by through the
            // SAME ALTER string the fresh-create path runs
            // (kChannelMemberAddedByColumnDdl), pragma_table_info-guarded. No
            // backfill: existing members read NULL. A replay over a v122
            // database is a no-op. Forward-only.
            SchemaMigration{
                122,
                [](Database& conn) -> std::expected<void, Error> {
                    bool present = false;
                    {
                        auto exists = Statement::create(conn, "SELECT 1 FROM pragma_table_info('channel_member') WHERE name = 'added_by'");
                        if (!exists)
                        {
                            return std::unexpected(exists.error());
                        }
                        auto has_column = exists->step();
                        if (!has_column)
                        {
                            return std::unexpected(has_column.error());
                        }
                        present = *has_column;
                    }
                    if (present)
                    {
                        return {};
                    }
                    return conn.execute(std::string(kChannelMemberAddedByColumnDdl));
                },
            },
            // v122 -> v123 --
            // channel_post.client_post_id + its partial
            // UNIQUE index through the SAME string the fresh-create path runs
            // (kChannelPostClientIdDdl), pragma_table_info-guarded. No
            // backfill: existing posts read NULL. A replay over a v123
            // database is a no-op. Forward-only.
            SchemaMigration{
                123,
                [](Database& conn) -> std::expected<void, Error> {
                    bool present = false;
                    {
                        auto exists = Statement::create(conn, "SELECT 1 FROM pragma_table_info('channel_post') WHERE name = 'client_post_id'");
                        if (!exists)
                        {
                            return std::unexpected(exists.error());
                        }
                        auto has_column = exists->step();
                        if (!has_column)
                        {
                            return std::unexpected(has_column.error());
                        }
                        present = *has_column;
                    }
                    if (present)
                    {
                        return {};
                    }
                    return conn.execute(std::string(kChannelPostClientIdDdl));
                },
            },
            // v123 -> v124 -- wake_event through the SAME string the fresh-create path
            // runs (kWakeEventDdl). Empty on arrival (no backfill); IF NOT
            // EXISTS throughout, so a replay over a v124 database is a no-op.
            // Forward-only.
            SchemaMigration{
                124,
                [](Database& conn) -> std::expected<void, Error> { return conn.execute(std::string(kWakeEventDdl)); },
            },
            // v124 -> v125
            // -- agent_session.status gains 'sleeping', plus slept_at and
            // sleep_requested_at through the SAME array the fresh-create path
            // runs (kAgentSessionSleepColumns, pragma_table_info-guarded).
            //
            // WHY NOT THE v109/v120 REBUILD: every earlier CHECK widening copied
            // the rows, DROPped the table and re-created it under
            // defer_foreign_keys. That is safe only when no child uses ON DELETE
            // CASCADE. agent_session is the parent of cascading children (its
            // reports, notifications, touched files, claims and watches), and
            // DROP TABLE runs an implicit DELETE that fires those actions:
            // the child rows are deleted even with
            // defer_foreign_keys ON, and foreign_keys cannot be switched
            // off inside this step's transaction. So the stored table SQL is
            // edited instead, SQLite's documented route for a constraint change
            // that does not alter the on-disk format (lang_altertable.html,
            // "Making Other Kinds Of Table Schema Changes"): writable_schema
            // around one UPDATE of sqlite_master, then a schema_version bump so
            // every connection re-reads the schema. No row is touched.
            // writable_schema is switched back off on the failure path too: it
            // is per-connection state that outlives a rolled-back transaction.
            //
            // Replay-safe: runs only while the stored SQL has
            // no 'sleeping' in it; a stored CHECK in any other shape refuses by
            // name rather than silently keeping the old vocabulary.
            //
            // Postgres (baseline v120, so this step runs there): DROP/ADD
            // CONSTRAINT under the default column-check name; idempotent by
            // construction, there is no stored SQL text to guard on.
            SchemaMigration{
                125,
                [](Database& conn) -> std::expected<void, Error> {
                    for (const auto& [column, ddl] : kAgentSessionSleepColumns)
                    {
                        bool present = false;
                        {
                            auto exists = Statement::create(conn, "SELECT 1 FROM pragma_table_info('agent_session') WHERE name = ?");
                            if (!exists)
                            {
                                return std::unexpected(exists.error());
                            }
                            if (auto bound = exists->bind(1, column); !bound)
                            {
                                return std::unexpected(bound.error());
                            }
                            auto row = exists->step();
                            if (!row)
                            {
                                return std::unexpected(row.error());
                            }
                            present = *row;
                        }
                        if (!present)
                        {
                            if (auto r = conn.execute(std::string(ddl)); !r)
                            {
                                return r;
                            }
                        }
                    }
                    if (conn.dialect() == Dialect::Postgres)
                    {
                        return conn.execute(kAgentSessionStatusWidenPgDdl);
                    }
                    std::string stored_sql;
                    // Scoped so the statement is finalized before any schema edit.
                    {
                        auto shape = Statement::create(conn, "SELECT sql FROM sqlite_master WHERE type = 'table' AND name = 'agent_session'");
                        if (!shape)
                        {
                            return std::unexpected(shape.error());
                        }
                        auto row = shape->step();
                        if (!row)
                        {
                            return std::unexpected(row.error());
                        }
                        if (*row)
                        {
                            stored_sql = shape->column_text(0);
                        }
                    }
                    if (stored_sql.find("'sleeping'") != std::string::npos)
                    {
                        return {};
                    }
                    if (stored_sql.find(kAgentSessionStatusCheckBefore) == std::string::npos)
                    {
                        return std::unexpected(Error{.code = 0,
                                                     .message = "schema v125: agent_session's stored SQL has no \"" +
                                                                std::string(kAgentSessionStatusCheckBefore) +
                                                                "\" to widen -- refusing to keep the old status vocabulary"});
                    }
                    std::int64_t schema_cookie = 0;
                    {
                        auto cookie = Statement::create(conn, "PRAGMA schema_version");
                        if (!cookie)
                        {
                            return std::unexpected(cookie.error());
                        }
                        auto row = cookie->step();
                        if (!row)
                        {
                            return std::unexpected(row.error());
                        }
                        schema_cookie = *row ? cookie->column_int64(0) : 0;
                    }
                    if (auto r = conn.execute("PRAGMA writable_schema = ON;"); !r)
                    {
                        return r;
                    }
                    auto edited = [&]() -> std::expected<void, Error> {
                        auto update = Statement::create(
                            conn, "UPDATE sqlite_master SET sql = replace(sql, ?1, ?2) WHERE type = 'table' AND name = 'agent_session'");
                        if (!update)
                        {
                            return std::unexpected(update.error());
                        }
                        if (auto bound = update->bind(1, kAgentSessionStatusCheckBefore); !bound)
                        {
                            return std::unexpected(bound.error());
                        }
                        if (auto bound = update->bind(2, kAgentSessionStatusCheckAfter); !bound)
                        {
                            return std::unexpected(bound.error());
                        }
                        if (auto stepped = update->step(); !stepped)
                        {
                            return std::unexpected(stepped.error());
                        }
                        return conn.execute("PRAGMA schema_version = " + std::to_string(schema_cookie + 1) + ";");
                    }();
                    if (auto off = conn.execute("PRAGMA writable_schema = OFF;"); !off && edited)
                    {
                        return off;
                    }
                    return edited;
                },
            },
            // v125 -> v126: the four run caps through
            // the SAME array the fresh-create path runs. Keeping the
            // Chief resident means its mirror profiles arrive with every cap off; this
            // runs only when the columns were just added, so a replay never undoes
            // what someone set since (the chart or the roles page may flip it).
            SchemaMigration{
                126,
                [](Database& conn) -> std::expected<void, Error> {
                    bool added = false;
                    for (const auto& [column, ddl] : kAgentProfileRunCapColumns)
                    {
                        bool present = false;
                        {
                            auto exists = Statement::create(conn, "SELECT 1 FROM pragma_table_info('agent_profile') WHERE name = ?");
                            if (!exists)
                            {
                                return std::unexpected(exists.error());
                            }
                            if (auto bound = exists->bind(1, column); !bound)
                            {
                                return std::unexpected(bound.error());
                            }
                            auto row = exists->step();
                            if (!row)
                            {
                                return std::unexpected(row.error());
                            }
                            present = *row;
                        }
                        if (!present)
                        {
                            if (auto r = conn.execute(std::string(ddl)); !r)
                            {
                                return r;
                            }
                            added = true;
                        }
                    }
                    if (!added)
                    {
                        return {};
                    }
                    return conn.execute(
                        "UPDATE agent_profile SET run_max_turns = 0, run_max_minutes = 0, run_max_tokens_w = 0, idle_sleep_minutes = 0 "
                        "WHERE profile_id IN (SELECT ev.profile_id FROM execution_variant ev "
                        "JOIN role_policy rp ON rp.policy_id = ev.policy_id WHERE rp.policy_key = 'chief');");
                },
            },
            // 127 was the meta table's rename step; removed it. A
            // database that predates kaarne_meta is refused by ensure_schema before anything is written.
            // -> v128 (the list runs 126 -> 128 since the 127 step was removed)
            // -- org_chart + org_chart_revision through the SAME string the
            // fresh-create path runs (kOrgChartDdl). Empty on arrival (no
            // backfill); IF NOT EXISTS throughout, so a replay over a v128
            // database is a no-op. Forward-only.
            SchemaMigration{
                128,
                [](Database& conn) -> std::expected<void, Error> { return conn.execute(std::string(kOrgChartDdl)); },
            },
            // -> v129 --
            // plan.org_chart_id and task.org_chart_id through the SAME array the
            // fresh-create path runs, each guarded by pragma_table_info so a
            // replay over a v129 database is a no-op. No backfill (NULL = inherit).
            SchemaMigration{
                129,
                [](Database& conn) -> std::expected<void, Error> {
                    for (const auto& [table, ddl] : kWorkOrgChartColumns)
                    {
                        auto exists = Statement::create(conn, "SELECT 1 FROM pragma_table_info(?1) WHERE name = 'org_chart_id'");
                        if (!exists)
                        {
                            return std::unexpected(exists.error());
                        }
                        if (auto bound = exists->bind(1, table); !bound)
                        {
                            return std::unexpected(bound.error());
                        }
                        auto row = exists->step();
                        if (!row)
                        {
                            return std::unexpected(row.error());
                        }
                        if (*row)
                        {
                            continue;
                        }
                        if (auto r = conn.execute(std::string(ddl)); !r)
                        {
                            return r;
                        }
                    }
                    return {};
                },
            },
            // -> v130 --
            // agent_session's chart binding through the SAME array and index the
            // fresh-create path runs, each column guarded by pragma_table_info so
            // a replay over a v130 database is a no-op. No backfill.
            SchemaMigration{
                130,
                [](Database& conn) -> std::expected<void, Error> {
                    for (const auto& [column, ddl] : kAgentSessionOrgColumns)
                    {
                        auto exists = Statement::create(conn, "SELECT 1 FROM pragma_table_info('agent_session') WHERE name = ?1");
                        if (!exists)
                        {
                            return std::unexpected(exists.error());
                        }
                        if (auto bound = exists->bind(1, column); !bound)
                        {
                            return std::unexpected(bound.error());
                        }
                        auto row = exists->step();
                        if (!row)
                        {
                            return std::unexpected(row.error());
                        }
                        if (*row)
                        {
                            continue;
                        }
                        if (auto r = conn.execute(std::string(ddl)); !r)
                        {
                            return r;
                        }
                    }
                    return conn.execute(std::string(kAgentSessionOrgNodeIndexDdl));
                },
            },
            // -> v131 -- the
            // per-day usage ledger and the refusal columns, through the SAME DDL and
            // array the fresh-create path runs. A replay is a no-op. No backfill: a
            // budget counts from here on.
            SchemaMigration{
                131,
                [](Database& conn) -> std::expected<void, Error> {
                    if (auto r = conn.execute(std::string(kOrgNodeUsageDayDdl)); !r)
                    {
                        return r;
                    }
                    for (const auto& [column, ddl] : kWakeEventRefusalColumns)
                    {
                        auto exists = Statement::create(conn, "SELECT 1 FROM pragma_table_info('wake_event') WHERE name = ?1");
                        if (!exists)
                        {
                            return std::unexpected(exists.error());
                        }
                        if (auto bound = exists->bind(1, column); !bound)
                        {
                            return std::unexpected(bound.error());
                        }
                        auto row = exists->step();
                        if (!row)
                        {
                            return std::unexpected(row.error());
                        }
                        if (*row)
                        {
                            continue;
                        }
                        if (auto r = conn.execute(std::string(ddl)); !r)
                        {
                            return r;
                        }
                    }
                    return {};
                },
            },
            // -> v132 -- the
            // question tier columns through the SAME array the fresh-create path
            // runs, each guarded by pragma_table_info so a replay is a no-op. No
            // backfill.
            SchemaMigration{
                132,
                [](Database& conn) -> std::expected<void, Error> {
                    for (const auto& [column, ddl] : kQuestionTierColumns)
                    {
                        auto exists = Statement::create(conn, "SELECT 1 FROM pragma_table_info('question') WHERE name = ?1");
                        if (!exists)
                        {
                            return std::unexpected(exists.error());
                        }
                        if (auto bound = exists->bind(1, column); !bound)
                        {
                            return std::unexpected(bound.error());
                        }
                        auto row = exists->step();
                        if (!row)
                        {
                            return std::unexpected(row.error());
                        }
                        if (*row)
                        {
                            continue;
                        }
                        if (auto r = conn.execute(std::string(ddl)); !r)
                        {
                            return r;
                        }
                    }
                    return {};
                },
            },
            // -> v133 -- the
            // lineage a usage day row counts for, through the SAME ALTER the fresh-create
            // path runs, guarded by pragma_table_info so a replay is a no-op, then the
            // backfill of the rows whose session still exists.
            SchemaMigration{
                133,
                [](Database& conn) -> std::expected<void, Error> {
                    auto exists = Statement::create(conn, "SELECT 1 FROM pragma_table_info('org_node_usage_day') WHERE name = 'lineage_id'");
                    if (!exists)
                    {
                        return std::unexpected(exists.error());
                    }
                    auto row = exists->step();
                    if (!row)
                    {
                        return std::unexpected(row.error());
                    }
                    if (!*row)
                    {
                        if (auto r = conn.execute(std::string(kOrgNodeUsageLineageColumnDdl)); !r)
                        {
                            return r;
                        }
                    }
                    return conn.execute(std::string(kOrgNodeUsageLineageBackfill));
                },
            },
            // v133 -> v134 -- task.status CHECK widened by
            // 'deferred'. The v125 route: the stored table SQL is edited in place
            // (writable_schema around one UPDATE of sqlite_master + a schema_version
            // bump), no row touched, no rebuild. Replay-safe: runs only while the stored
            // SQL has no 'deferred'; any other stored CHECK shape refuses by name.
            // Postgres: DROP/ADD CONSTRAINT under the default column-check name.
            SchemaMigration{
                134,
                [](Database& conn) -> std::expected<void, Error> {
                    if (conn.dialect() == Dialect::Postgres)
                    {
                        return conn.execute(kTaskStatusWidenPgDdl);
                    }
                    std::string stored_sql;
                    {
                        auto shape = Statement::create(conn, "SELECT sql FROM sqlite_master WHERE type = 'table' AND name = 'task'");
                        if (!shape)
                        {
                            return std::unexpected(shape.error());
                        }
                        auto row = shape->step();
                        if (!row)
                        {
                            return std::unexpected(row.error());
                        }
                        if (*row)
                        {
                            stored_sql = shape->column_text(0);
                        }
                    }
                    if (stored_sql.find("'deferred'") != std::string::npos)
                    {
                        return {};
                    }
                    if (stored_sql.find(kTaskStatusCheckBefore) == std::string::npos)
                    {
                        return std::unexpected(Error{.code = 0,
                                                     .message = "schema v134: task's stored SQL has no \"" + std::string(kTaskStatusCheckBefore) +
                                                                "\" to widen -- refusing to keep the old status vocabulary"});
                    }
                    std::int64_t schema_cookie = 0;
                    {
                        auto cookie = Statement::create(conn, "PRAGMA schema_version");
                        if (!cookie)
                        {
                            return std::unexpected(cookie.error());
                        }
                        auto row = cookie->step();
                        if (!row)
                        {
                            return std::unexpected(row.error());
                        }
                        schema_cookie = *row ? cookie->column_int64(0) : 0;
                    }
                    if (auto r = conn.execute("PRAGMA writable_schema = ON;"); !r)
                    {
                        return r;
                    }
                    auto edited = [&]() -> std::expected<void, Error> {
                        auto update = Statement::create(
                            conn, "UPDATE sqlite_master SET sql = replace(sql, ?1, ?2) WHERE type = 'table' AND name = 'task'");
                        if (!update)
                        {
                            return std::unexpected(update.error());
                        }
                        if (auto bound = update->bind(1, kTaskStatusCheckBefore); !bound)
                        {
                            return std::unexpected(bound.error());
                        }
                        if (auto bound = update->bind(2, kTaskStatusCheckAfter); !bound)
                        {
                            return std::unexpected(bound.error());
                        }
                        if (auto stepped = update->step(); !stepped)
                        {
                            return std::unexpected(stepped.error());
                        }
                        return conn.execute("PRAGMA schema_version = " + std::to_string(schema_cookie + 1) + ";");
                    }();
                    if (auto off = conn.execute("PRAGMA writable_schema = OFF;"); !off && edited)
                    {
                        return off;
                    }
                    return edited;
                },
            },
            // v134 -> v135 -- the
            // note kind/title columns through the SAME array the fresh-create path
            // runs, each guarded by pragma_table_info so a replay is a no-op. No
            // backfill; every existing row keeps NULL in both.
            SchemaMigration{
                135,
                [](Database& conn) -> std::expected<void, Error> {
                    for (const auto& [column, ddl] : kWorkEditHistoryNoteTypeColumns)
                    {
                        auto exists = Statement::create(conn, "SELECT 1 FROM pragma_table_info('work_edit_history') WHERE name = ?1");
                        if (!exists)
                        {
                            return std::unexpected(exists.error());
                        }
                        if (auto bound = exists->bind(1, column); !bound)
                        {
                            return std::unexpected(bound.error());
                        }
                        auto row = exists->step();
                        if (!row)
                        {
                            return std::unexpected(row.error());
                        }
                        if (*row)
                        {
                            continue;
                        }
                        if (auto r = conn.execute(std::string(ddl)); !r)
                        {
                            return r;
                        }
                    }
                    return {};
                },
            },
            // -> v136 -- the
            // change row's flow columns through the SAME array the fresh-create path
            // runs, each guarded by pragma_table_info so a replay is a no-op. No
            // backfill.
            SchemaMigration{
                136,
                [](Database& conn) -> std::expected<void, Error> {
                    for (const auto& [column, ddl] : kChangeFlowColumns)
                    {
                        auto exists = Statement::create(conn, "SELECT 1 FROM pragma_table_info('change') WHERE name = ?1");
                        if (!exists)
                        {
                            return std::unexpected(exists.error());
                        }
                        if (auto bound = exists->bind(1, column); !bound)
                        {
                            return std::unexpected(bound.error());
                        }
                        auto row = exists->step();
                        if (!row)
                        {
                            return std::unexpected(row.error());
                        }
                        if (*row)
                        {
                            continue;
                        }
                        if (auto r = conn.execute(std::string(ddl)); !r)
                        {
                            return r;
                        }
                    }
                    return {};
                },
            },
            // -> the question_attachment step
            // (its rung is kQuestionAttachmentStep) -- the table through the SAME
            // string the fresh-create path runs (kQuestionAttachmentDdl). Empty on
            // arrival (no backfill: no question has ever had a stored image); IF
            // NOT EXISTS, so a replay is a no-op. Forward-only.
            SchemaMigration{
                kQuestionAttachmentStep,
                [](Database& conn) -> std::expected<void, Error> { return conn.execute(std::string(kQuestionAttachmentDdl)); },
            },
            // -> the task_pin step (its rung is
            // kTaskPinStep) -- the table through the SAME string the fresh-create
            // path runs (kTaskPinDdl). Empty on arrival (no backfill: nobody has
            // pinned on the server yet); IF NOT EXISTS, so a replay is a no-op.
            // Dual-dialect (after the v120 Postgres baseline). Forward-only.
            SchemaMigration{
                kTaskPinStep,
                [](Database& conn) -> std::expected<void, Error> { return conn.execute(std::string(kTaskPinDdl)); },
            },
            // -> the org-bound step (its rung is kOrgBoundStep) -- agent_session.org_bound_by
            // + org_bound_at through the SAME array the fresh-create path runs, each column guarded by
            // pragma_table_info so a replay is a no-op. No backfill. Forward-only.
            SchemaMigration{
                kOrgBoundStep,
                [](Database& conn) -> std::expected<void, Error> {
                    for (const auto& [column, ddl] : kAgentSessionOrgBoundColumns)
                    {
                        auto exists = Statement::create(conn, "SELECT 1 FROM pragma_table_info('agent_session') WHERE name = ?1");
                        if (!exists)
                        {
                            return std::unexpected(exists.error());
                        }
                        if (auto bound = exists->bind(1, column); !bound)
                        {
                            return std::unexpected(bound.error());
                        }
                        auto row = exists->step();
                        if (!row)
                        {
                            return std::unexpected(row.error());
                        }
                        if (*row)
                        {
                            continue;
                        }
                        if (auto r = conn.execute(std::string(ddl)); !r)
                        {
                            return r;
                        }
                    }
                    return {};
                },
            },
            // -> the repo-names step (its rung is kRepoNamesStep) -- repo.repo_key
            // through the SAME array the fresh-create path runs (pragma_table_info-guarded), the NULL keys
            // backfilled, then the UNIQUE(workspace_id, repo_key) index and rename_map through the same strings.
            // root_path is read, never written. A replay adds nothing and rewrites no key. Dual-dialect (after
            // the v120 Postgres baseline). Forward-only.
            SchemaMigration{
                kRepoNamesStep,
                [](Database& conn) -> std::expected<void, Error> {
                    for (const auto& [column, ddl] : kRepoKeyColumns)
                    {
                        auto exists = Statement::create(conn, "SELECT 1 FROM pragma_table_info('repo') WHERE name = ?1");
                        if (!exists)
                        {
                            return std::unexpected(exists.error());
                        }
                        if (auto bound = exists->bind(1, column); !bound)
                        {
                            return std::unexpected(bound.error());
                        }
                        auto row = exists->step();
                        if (!row)
                        {
                            return std::unexpected(row.error());
                        }
                        if (*row)
                        {
                            continue;
                        }
                        if (auto r = conn.execute(std::string(ddl)); !r)
                        {
                            return r;
                        }
                    }
                    if (auto r = backfill_repo_keys(conn); !r)
                    {
                        return r;
                    }
                    if (auto r = conn.execute(std::string(kRepoKeyUniqueDdl)); !r)
                    {
                        return r;
                    }
                    return conn.execute(std::string(kRenameMapDdl));
                },
            },
            // -> the job step (its rung is kJobStep) -- the table and its indexes
            // through the SAME string the fresh-create path runs (kJobDdl). Empty on arrival (no backfill: index
            // jobs lived in memory only); IF NOT EXISTS, so a replay is a no-op. Dual-dialect. Forward-only.
            SchemaMigration{
                kJobStep,
                [](Database& conn) -> std::expected<void, Error> { return conn.execute(std::string(kJobDdl)); },
            },
            // -> the repo-link step (its rung is kRepoLinkStep) -- the table and its index
            // through the SAME string the fresh-create path runs (kRepoLinkDdl). Empty on arrival (no backfill: no
            // single-repo link existed); IF NOT EXISTS, so a replay is a no-op. Dual-dialect. Forward-only.
            SchemaMigration{
                kRepoLinkStep,
                [](Database& conn) -> std::expected<void, Error> { return conn.execute(std::string(kRepoLinkDdl)); },
            },
            // -> the api-resume step (its rung is kApiResumeStep) --
            // the eight agent_session.api_resume_* columns through the SAME array the fresh-create path runs, each
            // guarded by pragma_table_info so a replay is a no-op. No backfill. Dual-dialect. Forward-only.
            SchemaMigration{
                kApiResumeStep,
                [](Database& conn) -> std::expected<void, Error> {
                    for (const auto& [column, ddl] : kAgentSessionApiResumeColumns)
                    {
                        auto exists = Statement::create(conn, "SELECT 1 FROM pragma_table_info('agent_session') WHERE name = ?1");
                        if (!exists)
                        {
                            return std::unexpected(exists.error());
                        }
                        if (auto bound = exists->bind(1, column); !bound)
                        {
                            return std::unexpected(bound.error());
                        }
                        auto row = exists->step();
                        if (!row)
                        {
                            return std::unexpected(row.error());
                        }
                        if (*row)
                        {
                            continue;
                        }
                        if (auto r = conn.execute(std::string(ddl)); !r)
                        {
                            return r;
                        }
                    }
                    return {};
                },
            },
            // -> the task-deliverable step (its rung is kTaskDeliverableStep) -- the table
            // through the SAME string the fresh-create path runs (kTaskDeliverableDdl), and
            // agent_session_touched_file.written through the same ALTER string, guarded by column_exists. Empty on
            // arrival, no backfill; a replay is a no-op. Dual-dialect. Forward-only.
            SchemaMigration{
                kTaskDeliverableStep,
                [](Database& conn) -> std::expected<void, Error> {
                    if (auto r = conn.execute(std::string(kTaskDeliverableDdl)); !r)
                    {
                        return r;
                    }
                    auto exists = conn.column_exists("agent_session_touched_file", kTouchedFileWrittenColumn);
                    if (!exists)
                    {
                        return std::unexpected(exists.error());
                    }
                    return *exists ? std::expected<void, Error>{} : conn.execute(std::string(kTouchedFileWrittenDdl));
                },
            },
            // -> the work-change-counter step (its rung is kWorkChangeCounterStep) -- the
            // counter row (seeded once, random) and the triggers, through the SAME function the fresh-create path runs.
            // A replay is a no-op. Dual-dialect. Forward-only.
            SchemaMigration{
                kWorkChangeCounterStep,
                [](Database& conn) -> std::expected<void, Error> { return install_work_change_counter(conn); },
            },
            // -> the repo content-profile step (its rung is kRepoContentProfileStep) --
            // repo.content_profile_json + content_profile_override through the SAME array the fresh-create path runs,
            // each column guarded by pragma_table_info so a replay is a no-op. No backfill. Forward-only.
            SchemaMigration{
                kRepoContentProfileStep,
                [](Database& conn) -> std::expected<void, Error> {
                    for (const auto& [column, ddl] : kRepoContentProfileColumns)
                    {
                        auto exists = Statement::create(conn, "SELECT 1 FROM pragma_table_info('repo') WHERE name = ?1");
                        if (!exists)
                        {
                            return std::unexpected(exists.error());
                        }
                        if (auto bound = exists->bind(1, column); !bound)
                        {
                            return std::unexpected(bound.error());
                        }
                        auto row = exists->step();
                        if (!row)
                        {
                            return std::unexpected(row.error());
                        }
                        if (*row)
                        {
                            continue;
                        }
                        if (auto r = conn.execute(std::string(ddl)); !r)
                        {
                            return r;
                        }
                    }
                    return {};
                },
            },
            // -> the kept-row record step (its rung is kFileKeptStep) -- the table through the SAME
            // string the fresh-create path runs (kFileKeptDdl). Empty on arrival (no backfill); IF NOT EXISTS, so a
            // replay is a no-op. Dual-dialect. Forward-only.
            SchemaMigration{
                kFileKeptStep,
                [](Database& conn) -> std::expected<void, Error> { return conn.execute(std::string(kFileKeptDdl)); },
            },
        };
    } // namespace

    std::expected<void, Error> apply_migrations(Database& db, int from_version, std::span<const SchemaMigration> migrations)
    {
        for (const auto& migration : migrations)
        {
            if (migration.to_version <= from_version)
            {
                continue; // already applied
            }

            // This used to be a hand-rolled DEFERRED `BEGIN;` — the worst
            // locking case, since a DEFERRED
            // transaction starts as a reader and only upgrades to a writer
            // lock the moment its first write statement runs (here,
            // migration.apply's own DDL/DML). Every spawned kaarne.exe that
            // still has migrations to apply hits this at startup, so a
            // DEFERRED begin here is exactly what produces a SQLITE_BUSY
            // storm against any OTHER process already holding a write lock
            // at that instant — reusing Transaction::begin (which already
            // does BEGIN IMMEDIATE, Database.cpp:89) takes the write lock
            // up front instead, failing fast/waiting on busy_timeout rather
            // than racing to upgrade mid-transaction. In practice this loop
            // body runs at most once per process lifetime (a version bump
            // right after an upgrade) — ensure_schema's own `*version >=
            // kSchemaVersion` short-circuit above already skips calling this
            // function at all once every process is current, so there is no
            // "short-circuit ensure_schema" work left to do here beyond that
            // pre-existing check.
            auto transaction = Transaction::begin(db);
            if (!transaction)
            {
                return std::unexpected(transaction.error());
            }

            auto applied = migration.apply(db);
            if (!applied)
            {
                return applied; // Transaction's destructor rolls back
            }

            if (auto r = set_schema_version(db, migration.to_version); !r)
            {
                return r; // Transaction's destructor rolls back
            }

            if (auto r = transaction->commit(); !r)
            {
                return r;
            }
        }
        return {};
    }

    std::expected<std::optional<std::string_view>, Error> meta_table(Database& db)
    {
        auto exists = db.table_exists(kMetaTable);
        if (!exists)
        {
            return std::unexpected(exists.error());
        }
        return *exists ? std::optional<std::string_view>(kMetaTable) : std::optional<std::string_view>{};
    }

    // The catalog (not the meta table itself) is the source of truth for
    // whether this is a fresh database -- it always exists, so any failure
    // querying it is a real error, not "nothing created yet" (which a failed
    // query against the meta table directly couldn't distinguish from an
    // actual problem).
    std::expected<int, Error> schema_version(Database& db)
    {
        auto table = meta_table(db);
        if (!table)
        {
            return std::unexpected(table.error());
        }
        if (!*table)
        {
            return 0; // no meta table yet: fresh database
        }

        auto version_stmt = Statement::create(
            db,
            "SELECT value FROM " + std::string(**table) + " WHERE key = 'schema_version'");
        if (!version_stmt)
        {
            return std::unexpected(version_stmt.error());
        }

        auto version_row = version_stmt->step();
        if (!version_row)
        {
            return std::unexpected(version_row.error());
        }
        if (!*version_row)
        {
            return 0; // the meta table exists but has no schema_version row yet
        }

        // std::stoi throws on a corrupt/non-numeric
        // meta value — every other fallible operation in this
        // project surfaces through Error, so this one shouldn't be the
        // exception (an uncaught throw here would crash).
        const std::string raw_version = version_stmt->column_text(0);
        int version = 0;
        const auto parsed = std::from_chars(raw_version.data(), raw_version.data() + raw_version.size(), version);
        if (parsed.ec != std::errc{})
        {
            return std::unexpected(Error{.code = 0, .message = "schema_version: " + std::string(**table) + ".schema_version is not a valid integer: \"" + raw_version + "\""});
        }
        return version;
    }

    namespace
    {
        // A catalog that holds a table but no kaarne_meta was not made by this build (a
        // database from before the public release, or someone else's). The fresh create would either fail part-way on a
        // name it shares or build the schema beside the foreign tables, so it is refused by one sentence instead, before
        // anything is written. The probe reads the catalog natively -- SQLite: sqlite_master, internal sqlite_* tables
        // excluded; Postgres: pg_class in current_schema(), the same filter as PgSchema's compatibility view, which does not
        // exist yet on a schema this build never touched -- so it runs ahead of apply_session_settings: on SQLite not even
        // the WAL switch reaches the file, on Postgres no compatibility object is created.
        [[nodiscard]] std::expected<void, Error> refuse_foreign_catalog(Database& db)
        {
            auto table = meta_table(db);
            if (!table)
            {
                return std::unexpected(table.error());
            }
            if (*table)
            {
                return {};
            }
            const char* probe_sql = db.dialect() == Dialect::Postgres
                                        ? kForeignCatalogProbePgSql
                                        : "SELECT 1 FROM sqlite_master WHERE type = 'table' AND name NOT LIKE 'sqlite\\_%' ESCAPE '\\' LIMIT 1";
            bool foreign = false;
            {
                // Scoped: the probe is finalized before anything else runs on this connection.
                auto probe = Statement::create(db, probe_sql);
                if (!probe)
                {
                    return std::unexpected(probe.error());
                }
                auto row = probe->step();
                if (!row)
                {
                    return std::unexpected(row.error());
                }
                foreign = *row;
            }
            if (foreign)
            {
                return std::unexpected(Error{.code = 0,
                                             .message = "this database has tables but no kaarne_meta: it was not created by this build "
                                                        "(a database from before the public release is not supported); use a fresh home"});
            }
            return {};
        }
    } // namespace

    std::expected<void, Error> ensure_schema(Database& db)
    {
        // Before anything is written (refuse_foreign_catalog's comment): a database this build did not create.
        if (auto r = refuse_foreign_catalog(db); !r)
        {
            return r;
        }

        // The session-
        // scoped PRAGMAs that used to be set right here (journal_mode=WAL,
        // checked; foreign_keys; busy_timeout; synchronous) belong to the
        // driver now -- SqliteConnection::apply_session_settings
        // (SqliteDriver.cpp) runs exactly those statements, in the same
        // order, with the same error texts, and still at this point: before
        // schema_version() and any migration. Not moved into the driver's
        // open(): connections that never run ensure_schema (PeriodicBackup's
        // source/destination, kaarne-index, read-only opens) keep their
        // current settings.
        if (auto r = db.apply_session_settings(); !r)
        {
            return r;
        }

        auto version = schema_version(db);
        if (!version)
        {
            return std::unexpected(version.error());
        }

        // A Postgres
        // database starts at the baseline (the fresh create below, rendered by
        // PgDriver); no step at or below it ever runs there. A Postgres
        // database stamped between 0 and the baseline was not made by Kaarne.
        static_assert(Pg::kPostgresBaselineVersion <= kSchemaVersion);
        if (db.dialect() == Dialect::Postgres && *version > 0 && *version < Pg::kPostgresBaselineVersion)
        {
            return std::unexpected(Error{.code = 0,
                                         .message = "postgres database schema v" + std::to_string(*version) + " predates the Postgres baseline v" +
                                                    std::to_string(Pg::kPostgresBaselineVersion) +
                                                    "; Kaarne never creates such a database (move SQLite data with the export/import path instead)"});
        }

        if (*version == 0)
        {
            // Fresh database: create everything at the current schema
            // directly. Nothing to migrate FROM, so there's no reason to
            // replay history one version at a time.
            //
            // This used to be two separate
            // autocommits — a failure partway through kSchemaDdl's many
            // CREATE TABLEs left a half-created schema still at version 0,
            // and every later start would fail on "table already exists"
            // trying to create the tables that DID make it through. One
            // transaction, same as apply_migrations already does for each
            // migration step.
            auto transaction = Transaction::begin(db);
            if (!transaction)
            {
                return std::unexpected(transaction.error());
            }
            if (auto r = db.execute(kSchemaDdl); !r)
            {
                return r;
            }
            // The search engine creates its own tables.
            if (auto r = search_index(db).create_tables(db); !r)
            {
                return r;
            }
            // delivery_attempt's DDL lives in one place
            // (DeliveryAttemptSchema.hpp), shared with the v91 migration.
            if (auto r = db.execute(std::string(kDeliveryAttemptDdl)); !r)
            {
                return r;
            }
            // role policies / execution variants.
            if (auto r = db.execute(std::string(kRolePolicyDdl)); !r)
            {
                return r;
            }
            // per-member thread read watermarks.
            if (auto r = db.execute(std::string(kMessageThreadReadDdl)); !r)
            {
                return r;
            }
            // goal / goal_stage / work_edit_history
            // (moved out of kSchemaDdl so the v101 rebuild shares them) and
            // goal_gate / review / change. No backfill: a fresh database has
            // no goals or stages yet.
            for (const std::string_view ddl : {kGoalDdl, kGoalStageDdl, kWorkEditHistoryDdl, kGoalGateDdl, kReviewDdl, kChangeDdl})
            {
                if (auto r = db.execute(std::string(ddl)); !r)
                {
                    return r;
                }
            }
            // Channels + thread participants. No
            // backfill: a fresh database has no threads yet.
            for (const std::string_view ddl : kInboxChannelsDdl)
            {
                if (auto r = db.execute(std::string(ddl)); !r)
                {
                    return r;
                }
            }
            // The same ALTER string the v103 step runs.
            if (auto r = db.execute(std::string(kAgentSessionScopeRepoColumnDdl)); !r)
            {
                return r;
            }
            // The same ALTER strings the v104 step runs.
            for (const auto& column : kAgentSessionRotationAttemptColumns)
            {
                if (auto r = db.execute(std::string(column.ddl)); !r)
                {
                    return r;
                }
            }
            // The same ALTER string the v105 step runs.
            if (auto r = db.execute(std::string(kGoalStageBodyColumnDdl)); !r)
            {
                return r;
            }
            // The same DDL the v106 step runs.
            if (auto r = db.execute(std::string(kThreadAttachmentDdl)); !r)
            {
                return r;
            }
            // The same DDL the v107 step runs (empty).
            if (auto r = db.execute(std::string(kRolePolicyRefDdl)); !r)
            {
                return r;
            }
            // The same DDL the v108 step runs (empty).
            if (auto r = db.execute(std::string(kReapRunDdl)); !r)
            {
                return r;
            }
            // The same DDL the v109 rebuild runs.
            if (auto r = db.execute(std::string(kGateAttestationDdl)); !r)
            {
                return r;
            }
            // The same ALTER strings the v110 step runs.
            for (const auto& column : kAgentSessionHostColumns)
            {
                if (auto r = db.execute(std::string(column.ddl)); !r)
                {
                    return r;
                }
            }
            // The same DDL the v111 step runs (empty).
            if (auto r = db.execute(std::string(kTestCaseHistoryDdl)); !r)
            {
                return r;
            }
            // The same DDL the v112 rebuild runs, then
            // the same ALTER strings the v112 step runs.
            if (auto r = db.execute(std::string(kRunnerCommandDdl)); !r)
            {
                return r;
            }
            for (const auto& column : kModelHostChannelColumns)
            {
                if (auto r = db.execute(std::string(column.ddl)); !r)
                {
                    return r;
                }
            }
            // The same DDL the v113 step runs (empty).
            if (auto r = db.execute(std::string(kBriefRevisionDdl)); !r)
            {
                return r;
            }
            // The same ALTER string the v114 step runs.
            if (auto r = db.execute(std::string(kAgentSessionPromptResolutionColumnDdl)); !r)
            {
                return r;
            }
            // The same DDL the v115 step runs (empty, so
            // no backfill is needed).
            if (auto r = db.execute(std::string(kMemoryRetentionDdl)); !r)
            {
                return r;
            }
            // The same ALTER string the v116 step runs.
            if (auto r = db.execute(std::string(kEndpointRuntimeColumnDdl)); !r)
            {
                return r;
            }
            // The same UNIQUE index the v117 step builds.
            if (auto r = db.execute(std::string(kEndpointLabelUniqueDdl)); !r)
            {
                return r;
            }
            // The same ALTER string the v118 step runs.
            if (auto r = db.execute(std::string(kAgentSessionMeteredGrantColumnDdl)); !r)
            {
                return r;
            }
            if (auto r = db.execute(std::string(kEndpointDailyBudgetColumnDdl)); !r)
            {
                return r;
            }
            // The same DDL and ALTER strings the v121 step runs.
            if (auto r = db.execute(std::string(kRolePolicyProposalDdl)); !r)
            {
                return r;
            }
            for (const auto& column : kRolePolicyRevisionHistoryColumns)
            {
                if (auto r = db.execute(std::string(column.ddl)); !r)
                {
                    return r;
                }
            }
            // The same ALTER string the v122 step runs.
            if (auto r = db.execute(std::string(kChannelMemberAddedByColumnDdl)); !r)
            {
                return r;
            }
            // The same string the v123 step runs.
            if (auto r = db.execute(std::string(kChannelPostClientIdDdl)); !r)
            {
                return r;
            }
            // The same DDL the v124 step runs.
            if (auto r = db.execute(std::string(kWakeEventDdl)); !r)
            {
                return r;
            }
            // The same ALTER strings the v125 step runs;
            // the widened status CHECK is already in kSchemaDdl.
            for (const auto& [column, ddl] : kAgentSessionSleepColumns)
            {
                (void)column;
                if (auto r = db.execute(std::string(ddl)); !r)
                {
                    return r;
                }
            }
            // The same ALTER strings the v126 step runs.
            for (const auto& [column, ddl] : kAgentProfileRunCapColumns)
            {
                (void)column;
                if (auto r = db.execute(std::string(ddl)); !r)
                {
                    return r;
                }
            }
            // The same DDL the v128 step runs.
            if (auto r = db.execute(std::string(kOrgChartDdl)); !r)
            {
                return r;
            }
            // The same ALTER strings the v129 step runs.
            for (const auto& [table, ddl] : kWorkOrgChartColumns)
            {
                (void)table;
                if (auto r = db.execute(std::string(ddl)); !r)
                {
                    return r;
                }
            }
            // The same ALTER strings and index the v130 step runs.
            for (const auto& [column, ddl] : kAgentSessionOrgColumns)
            {
                (void)column;
                if (auto r = db.execute(std::string(ddl)); !r)
                {
                    return r;
                }
            }
            if (auto r = db.execute(std::string(kAgentSessionOrgNodeIndexDdl)); !r)
            {
                return r;
            }
            // The same DDL and ALTER strings the v131 step runs.
            if (auto r = db.execute(std::string(kOrgNodeUsageDayDdl)); !r)
            {
                return r;
            }
            for (const auto& [column, ddl] : kWakeEventRefusalColumns)
            {
                (void)column;
                if (auto r = db.execute(std::string(ddl)); !r)
                {
                    return r;
                }
            }
            // The same ALTER strings the v132 step runs.
            for (const auto& [column, ddl] : kQuestionTierColumns)
            {
                (void)column;
                if (auto r = db.execute(std::string(ddl)); !r)
                {
                    return r;
                }
            }
            // The same ALTER the v133 step runs. Nothing to backfill.
            if (auto r = db.execute(std::string(kOrgNodeUsageLineageColumnDdl)); !r)
            {
                return r;
            }
            // The same ALTER strings the v135 step runs.
            for (const auto& [column, ddl] : kWorkEditHistoryNoteTypeColumns)
            {
                (void)column;
                if (auto r = db.execute(std::string(ddl)); !r)
                {
                    return r;
                }
            }
            // The same ALTER strings the v136 step runs.
            for (const auto& [column, ddl] : kChangeFlowColumns)
            {
                (void)column;
                if (auto r = db.execute(std::string(ddl)); !r)
                {
                    return r;
                }
            }
            // The question_attachment step: the same DDL the step runs.
            if (auto r = db.execute(std::string(kQuestionAttachmentDdl)); !r)
            {
                return r;
            }
            // The task_pin step: the same DDL the step runs.
            if (auto r = db.execute(std::string(kTaskPinDdl)); !r)
            {
                return r;
            }
            // The org-bound step: the same ALTER strings the step runs. Nothing to backfill.
            for (const auto& [column, ddl] : kAgentSessionOrgBoundColumns)
            {
                (void)column;
                if (auto r = db.execute(std::string(ddl)); !r)
                {
                    return r;
                }
            }
            // The repo-names step: the same ALTER, index and DDL strings the step runs. No
            // repo row exists yet, so there is nothing to backfill.
            for (const auto& [column, ddl] : kRepoKeyColumns)
            {
                (void)column;
                if (auto r = db.execute(std::string(ddl)); !r)
                {
                    return r;
                }
            }
            if (auto r = db.execute(std::string(kRepoKeyUniqueDdl)); !r)
            {
                return r;
            }
            if (auto r = db.execute(std::string(kRenameMapDdl)); !r)
            {
                return r;
            }
            // The job step: the same DDL the step runs.
            if (auto r = db.execute(std::string(kJobDdl)); !r)
            {
                return r;
            }
            // The repo-link step: the same DDL the step runs.
            if (auto r = db.execute(std::string(kRepoLinkDdl)); !r)
            {
                return r;
            }
            // The api-resume step: the same ALTER strings the step runs. Nothing to backfill.
            for (const auto& [column, ddl] : kAgentSessionApiResumeColumns)
            {
                (void)column;
                if (auto r = db.execute(std::string(ddl)); !r)
                {
                    return r;
                }
            }
            // The task-deliverable step: the same DDL and ALTER strings the step runs.
            if (auto r = db.execute(std::string(kTaskDeliverableDdl)); !r)
            {
                return r;
            }
            if (auto r = db.execute(std::string(kTouchedFileWrittenDdl)); !r)
            {
                return r;
            }
            // The repo content-profile step: the same ALTER strings the step runs. Nothing to backfill.
            for (const auto& [column, ddl] : kRepoContentProfileColumns)
            {
                (void)column;
                if (auto r = db.execute(std::string(ddl)); !r)
                {
                    return r;
                }
            }
            // The kept-row record step: the same DDL the step runs.
            if (auto r = db.execute(std::string(kFileKeptDdl)); !r)
            {
                return r;
            }
            // The work-change-counter step: the same function the step runs, after every table exists.
            if (auto r = install_work_change_counter(db); !r)
            {
                return r;
            }
            if (auto r = set_schema_version(db, kSchemaVersion); !r)
            {
                return r;
            }
            return transaction->commit();
        }

        // Downgrade guard: a database stamped
        // NEWER than this binary's kSchemaVersion was written by a newer
        // Kaarne and may hold retained state (delivery_attempt rows, envelope
        // bodies, ...) this binary would drain/display/replay without
        // understanding it. Refuse by default; KAARNE_ALLOW_NEWER_SCHEMA=1
        // (env only, no config knob) opens it at the caller's own risk. The
        // override never rewrites schema_version — the database stays at
        // its newer version. Equal and older databases are unaffected.
        if (*version > kSchemaVersion)
        {
            const auto allow = brand_env("ALLOW_NEWER_SCHEMA");
            if (!allow || *allow != "1")
            {
                return std::unexpected(Error{
                    .code = 0,
                    .message = "database schema v" + std::to_string(*version) + " is newer than this binary (v" +
                               std::to_string(kSchemaVersion) +
                               "); run a newer Kaarne or set KAARNE_ALLOW_NEWER_SCHEMA=1 to open at your own risk"});
            }
        }

        if (*version >= kSchemaVersion)
        {
            return {}; // already current — no-op past the PRAGMAs above
        }

        if (auto r = apply_migrations(db, *version, kMigrations); !r)
        {
            return r;
        }

        // Defends against a silently incomplete kMigrations list (a gap
        // between the highest defined to_version and kSchemaVersion) —
        // apply_migrations succeeding is not the same claim as "reached
        // kSchemaVersion", and conflating the two is exactly the kind of
        // overclaiming this project has flagged elsewhere (see task_status's
        // own honesty fixes).
        auto reached = schema_version(db);
        if (!reached)
        {
            return std::unexpected(reached.error());
        }
        if (*reached != kSchemaVersion)
        {
            return std::unexpected(Error{
                .code = 0,
                .message = "ensure_schema: no migration path from version " + std::to_string(*version) + " to " +
                           std::to_string(kSchemaVersion) + " (reached " + std::to_string(*reached) + ")"});
        }

        // The work-change counter's triggers once more: a step after kWorkChangeCounterStep that
        // rebuilds a counted table (CREATE new, copy, DROP, RENAME) drops that table's triggers with it, and the board
        // would then answer 304 over writes nobody counted. Idempotent: on any other walk it changes nothing.
        {
            auto transaction = Transaction::begin(db);
            if (!transaction)
            {
                return std::unexpected(transaction.error());
            }
            if (auto r = install_work_change_counter(db); !r)
            {
                return r;
            }
            if (auto r = transaction->commit(); !r)
            {
                return r;
            }
        }

        return {};
    }
} // namespace kaarne::Storage
