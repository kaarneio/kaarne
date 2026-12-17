// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

#include "kaarne/Embedding/Provider.hpp"
#include "kaarne/Error.hpp"
#include "kaarne/Storage/Database.hpp"

#include <chrono>
#include <cstdint>
#include <expected>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

// Forward-declared, not included — Threadix::Threadpool is only used here as
// a pointer parameter, and pulling the real header in would force every
// consumer of Embeddings.hpp to see Threadix even when
// KAARNE_ENABLE_THREADING is off (where the type is never defined at all,
// which is fine: an incomplete type behind a pointer never needs a
// definition unless something dereferences it).
namespace Threadix
{
    class Threadpool;
} // namespace Threadix

namespace kaarne::Storage
{
    // Forward-declared, not included -- same reasoning as
    // Threadix::Threadpool above: only ever used here as a pointer
    // parameter.
    class WriteQueue;

    // Embeds every symbol_current row that doesn't yet have an `embedding`
    // row for (owner_kind='symbol', representation, provider.model()).
    // representation "code" slices the symbol's own bytes out of
    // blob.content via its stored [start_byte, end_byte) — the same bytes
    // Symbol::text held before step 1 stopped persisting it.
    // representation "identity" embeds "qualified_name (kind)" instead —
    // cheap, useful for "find the thing called roughly X" per the
    // schema notes.
    //
    // Batches provider.embed() calls (batch_size texts per HTTP request)
    // rather than one request per symbol. A provider failure aborts the
    // whole call and nothing partial is written for that batch — matches
    // Provider::embed's own all-or-nothing contract.
    //
    // `file_id`, when given, scopes the scan to just that file's symbols
    // instead of the whole repo — what `index` uses so embedding a newly
    // indexed file costs one bounded call, not an unbounded catch-up scan
    // over every previously-unembedded symbol in the database.
    //
    // `pool`, when given, dispatches batches onto it instead of the
    // ephemeral per-call pool this function otherwise constructs when
    // KAARNE_ENABLE_THREADING is on — pass Server's one persistent pool so
    // `high_priority` (mapped to Threadix::ETaskAffinity::High/Low
    // internally — kept out of this header the same way Threadpool itself
    // is) actually has something to arbitrate between. An interactive,
    // single-file call should be High; a background bulk-index job's
    // batches should be Low, so they never make a foreground request wait
    // behind a large queued backlog.
    //
    // Returns the number of symbols newly embedded.
    //
    // `unlock_during_network_io`/`note_unlocked_ms`
    // (dispatch_mutex narrowing): this function's own three-phase
    // shape — DB read (find_pending_symbols/build_batches), then the
    // provider.embed() network calls (run_batches, which touches `db`
    // not at all), then DB writes (the insert_embedding loop) — is
    // EXACTLY the read/release/I-O/reacquire/write pattern used
    // throughout, so a caller that's holding a lock across
    // this whole call (DirectoryIndexJob.cpp's own job.db_mutex, wired
    // to Server's dispatch_mutex_ — the SAME lock every tool call/API
    // route serializes on) can pass it here to release it for JUST the
    // run_batches phase rather than the whole call, so parallel embedding
    // HTTP calls are not held under dispatch_mutex_. `unlock_during_network_io` is unlocked before run_batches
    // and relocked immediately after (a caller must still be holding it
    // when this function is entered, same as before this parameter
    // existed); `note_unlocked_ms`, when given, is called with the
    // elapsed unlocked duration so a caller wrapping this in its own
    // long-hold timer can exclude that interval from what it reports as
    // "held" (see Server::ScopedMutexHoldTimer's own excluded_ms — this
    // mirrors that same discipline at the Storage layer, which has no
    // dependency on Mcp and so can't use Mcp::UnlockForSlowIo directly).
    // Both default to no-op (nullptr/empty) for every OTHER existing
    // caller (ToolsMemory.cpp, ToolsIndex.cpp, RemoteIngestJob.cpp),
    // which keep running exactly as before — only this specific
    // caller's lock is narrowed, not every embed_symbols call site.
    // `queue`, when given, is the process's ONE shared Storage::WriteQueue
    // (Server::write_queue()) -- the
    // write-only tail (the insert_embedding transaction, strictly AFTER
    // the network phase below) submits through it instead of opening a
    // second, competing queue instance over the same connection. nullptr
    // (every direct-call test, search_test.cpp) falls back to a
    // locally-scoped WriteQueue over `db` for just that one write, the
    // same nullable convention DirectoryIndexJob::write_queue/
    // RemoteIngestJob::write_queue use.
    [[nodiscard]] std::expected<int, Error> embed_symbols(
        Database& db,
        const Embedding::Provider& provider,
        std::string_view representation,
        int batch_size = 32,
        std::optional<std::int64_t> file_id = std::nullopt,
        Threadix::Threadpool* pool = nullptr,
        bool high_priority = false,
        std::mutex* unlock_during_network_io = nullptr,
        std::function<void(std::chrono::milliseconds)> note_unlocked_ms = nullptr,
        WriteQueue* queue = nullptr);

    // The `owner_kind='memory'` counterpart to embed_symbols above — a path that
    // never existed at all (not untested,
    // genuinely dead: `Search.cpp`'s memory semantic branch has always had
    // an empty corpus to search, in every database that has ever run
    // Kaarne, since nothing wrote a memory embedding row for it to find).
    // Same batching/threadpool machinery as embed_symbols, reused, not
    // duplicated; the only real difference is the source text — a memory
    // has no byte range into a blob the way a symbol does, so the
    // embedded text is always `title + "\n\n" + body`, the same combined
    // text `memory_fts` already indexes lexically. `representation` still
    // has to be the SAME string a caller later searches with — Search.cpp
    // passes one `representation` value into both the symbol and memory
    // `load_embeddings` calls, so a memory embedded under a different
    // representation than the query would simply never be found, exactly
    // like a symbol would.
    //
    // `memory_id`, when given, scopes the scan to just that one memory —
    // what `remember` uses so writing one memory costs one bounded call,
    // not a catch-up scan over every previously-unembedded memory in the
    // database.
    // `queue` -- same shared-instance/nullable-fallback shape
    // as embed_symbols' own `queue` parameter above.
    [[nodiscard]] std::expected<int, Error> embed_memories(
        Database& db,
        const Embedding::Provider& provider,
        std::string_view representation,
        int batch_size = 32,
        std::optional<std::string_view> memory_id = std::nullopt,
        Threadix::Threadpool* pool = nullptr,
        bool high_priority = false,
        WriteQueue* queue = nullptr);

    // The plan/task counterpart to embed_memories:
    // `embedding.owner_kind` gains 'plan' and 'task' (both scanned in one
    // call — they share a search corpus, so they share an embed pass).
    // Text is title + "\n\n" + summary/body, the same combination
    // work_fts indexes lexically, under the same representation rule
    // embed_memories documents. Superseded plans are never embedded
    // (they're unsearchable, matching search's own filter); tasks embed
    // regardless of status — a done task remains findable. `owner_id`,
    // when given, scopes to that one plan OR task — what the `work` tool
    // uses so one write costs one bounded call.
    // `queue` -- same shared-instance/nullable-fallback shape
    // as embed_symbols' own `queue` parameter above.
    [[nodiscard]] std::expected<int, Error> embed_work(
        Database& db,
        const Embedding::Provider& provider,
        std::string_view representation,
        int batch_size = 32,
        std::optional<std::string_view> owner_id = std::nullopt,
        Threadix::Threadpool* pool = nullptr,
        bool high_priority = false,
        WriteQueue* queue = nullptr);

    // ------------------------------------------------------------------
    // The bounded,
    // three-phase pieces the whole-index embed backfill
    // (Indexing/EmbedBackfillJob) is built from. embed_symbols/
    // embed_memories/embed_work above stay exactly as they are; with
    // file_id/memory_id/owner_id = nullopt each of them scans EVERYTHING
    // pending and writes it in one transaction after every network call,
    // and embed_memories/embed_work have no way to release a caller's lock
    // around the network — fine for one file or one memory, wrong for a
    // cancellable background pass over a whole database. These functions
    // reuse the SAME pending scans (the LEFT JOIN on the embedding PK), the
    // SAME source text and the SAME insert, split so the caller owns each
    // phase's lock:
    //   collect (READ, under the caller's db lock)
    //   -> provider.embed() (NETWORK, no lock — the caller's business)
    //   -> write_embedding_chunk (WRITE, inside a WriteQueue job).
    // ------------------------------------------------------------------

    // Which owner family a backfill step works on. Work covers both 'plan'
    // and 'task' rows (they share one corpus, as in embed_work).
    enum class EmbedOwnerFamily
    {
        Symbol,
        Memory,
        Work,
    };

    [[nodiscard]] std::string_view embed_owner_family_name(EmbedOwnerFamily family) noexcept;

    // Rows that have no `embedding` row for (representation, model) — the
    // exact sets embed_symbols/embed_memories/embed_work would embed with no
    // scope argument (superseded memories and plans excluded, as there).
    struct PendingEmbeddingCounts
    {
        std::int64_t symbol = 0;
        std::int64_t memory = 0;
        std::int64_t work = 0;

        [[nodiscard]] std::int64_t total() const noexcept { return symbol + memory + work; }
    };

    [[nodiscard]] std::expected<PendingEmbeddingCounts, Error> count_pending_embeddings(
        Database& db, std::string_view representation, std::string_view model);

    // One row per (model, representation, owner_kind) present in the
    // `embedding` table, with its row count — what "rows exist for another
    // model" is computed from. Ordered by model, representation, owner_kind.
    struct EmbeddingModelRows
    {
        std::string model;
        std::string representation;
        std::string owner_kind;
        std::int64_t count = 0;
    };

    [[nodiscard]] std::expected<std::vector<EmbeddingModelRows>, Error> list_embedding_models(Database& db);

    // One bounded batch of pending rows with the exact text each would be
    // embedded from. `texts[i]` belongs to (`owner_kinds[i]`, `owner_ids[i]`).
    struct EmbeddingChunk
    {
        EmbedOwnerFamily family = EmbedOwnerFamily::Symbol;
        std::vector<std::string> owner_kinds;
        std::vector<std::string> owner_ids;
        std::vector<std::string> texts;

        [[nodiscard]] bool empty() const noexcept { return texts.empty(); }
        [[nodiscard]] std::size_t size() const noexcept { return texts.size(); }
    };

    // READ phase. At most `max_rows` (>= 1) pending rows of `family` for
    // (representation, model), ordered by (owner_kind, owner_id) and
    // strictly after the keyset cursor (`after_owner_kind`,
    // `after_owner_id`) — pass the previous chunk's last row to continue,
    // empty strings to start from the beginning (`after_owner_kind` only
    // matters for Work, whose rows span 'plan' then 'task'). Touches `db`
    // only; never the network. An empty chunk means nothing of `family` is
    // pending after the cursor.
    [[nodiscard]] std::expected<EmbeddingChunk, Error> collect_pending_embedding_chunk(
        Database& db,
        EmbedOwnerFamily family,
        std::string_view representation,
        std::string_view model,
        int max_rows,
        std::string_view after_owner_kind = {},
        std::string_view after_owner_id = {});

    // WRITE phase — call it INSIDE a WriteQueue job, with that job's
    // Database. Writes every vector of `chunk` in ONE transaction, or
    // nothing at all: a vector-count mismatch is refused before the
    // transaction begins, and any insert failure rolls the whole chunk
    // back. `INSERT ... ON CONFLICT DO NOTHING` on the embedding PK, so a
    // row another writer (the per-file indexer, remember, work) committed
    // between collect and write is kept, not duplicated and not an error.
    // Returns the number of rows actually inserted.
    [[nodiscard]] std::expected<int, Error> write_embedding_chunk(
        Database& write_db,
        const EmbeddingChunk& chunk,
        const std::vector<std::vector<float>>& vectors,
        std::string_view representation,
        std::string_view model);

    // Purge: deletes every `embedding` row whose
    // model is in `models`, in ONE transaction, and never a row whose model
    // equals `keep_model` (a `models` list naming it is refused outright,
    // nothing deleted). Call it INSIDE a WriteQueue job. The policy checks
    // (explicit confirmation, backfill complete) belong to the caller;
    // this is only the deletion. `expected_count`, when given, is checked
    // INSIDE the transaction against the rows those models hold right now
    // and a mismatch deletes nothing — the caller's confirmed count is
    // binding at the moment of deletion, not just when it was read.
    // Returns the number of rows deleted.
    [[nodiscard]] std::expected<std::int64_t, Error> purge_embeddings_for_models(
        Database& write_db,
        const std::vector<std::string>& models,
        std::string_view keep_model,
        std::optional<std::int64_t> expected_count = std::nullopt);
} // namespace kaarne::Storage
