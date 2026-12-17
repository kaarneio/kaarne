// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

#include "kaarne/Embedding/Provider.hpp"
#include "kaarne/Error.hpp"
#include "kaarne/Storage/Database.hpp"
#include "kaarne/Storage/Embeddings.hpp"
#include "kaarne/Tasks/TaskRegistry.hpp"

#include <cstddef>
#include <cstdint>
#include <expected>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace kaarne::Storage
{
    class WriteQueue;
} // namespace kaarne::Storage

namespace kaarne::Vector
{
    class Store;
} // namespace kaarne::Vector

// The whole-index embed
// backfill: one cancellable background job that embeds every symbol, memory
// and plan/task row that has no `embedding` row for the CURRENT provider's
// model, with progress per owner kind, detection of rows that belong to
// another model, and a purge of those rows that only
// ever runs on an explicit, count-confirmed request once the current model's
// backfill is complete.
//
// Shape of one chunk (one provider batch), repeated until nothing is pending:
//   READ    Vector::Store::collect_pending under `db_mutex` (the Server's
//           dispatch_mutex_ — the reader connection is shared with every tool
//           call and route), then the lock is RELEASED;
//   NETWORK provider->embed(texts) with NO lock held (neither db_mutex nor
//           any WriteQueue job is open);
//   WRITE   Vector::Store::upsert inside ONE WriteQueue job (one transaction,
//           whole chunk or nothing), awaited with no lock held;
//   then progress is published and the cancel token is checked.
// So a provider failure, a short answer, or a write failure never leaves part
// of a chunk behind, a cancel always stops on a chunk boundary, and a resumed
// run (simply starting again) skips everything already written — the pending
// scan is a LEFT JOIN on the embedding PK, and the insert is ON CONFLICT DO
// NOTHING, so nothing is ever written twice.
namespace kaarne::Indexing
{
    // Error::code of a POLICY refusal (no provider, bad batch size, purge not
    // confirmed / backfill incomplete / count mismatch) — the caller's input
    // or the state is wrong, not the database. Distinct from every SQLite
    // result code a Storage error carries.
    inline constexpr int kEmbedBackfillRefused = -40001;

    struct EmbedBackfillKindProgress
    {
        std::int64_t pending_at_start = 0;
        std::int64_t embedded = 0; // rows this job inserted
    };

    // What GET/status shows for one job. Copied out under the tracker's lock.
    struct EmbedBackfillSnapshot
    {
        std::string task_id;
        std::string model;
        std::string representation;
        int batch_size = 0;
        // "working" | "completed" | "cancelled" | "failed"
        std::string state;
        std::string error;
        std::string current_kind; // "symbol" | "memory" | "work" while working, else empty
        EmbedBackfillKindProgress symbol;
        EmbedBackfillKindProgress memory;
        EmbedBackfillKindProgress work;
        std::int64_t chunks_committed = 0;
        // Rows of OTHER models found at start (refreshed when the job ends).
        // Non-empty = "rows exist for another model"; reported, never deleted
        // by the job itself.
        std::vector<Storage::EmbeddingModelRows> other_model_rows;
        // Pending for the current model when the job ended (nullopt while working).
        std::optional<Storage::PendingEmbeddingCounts> pending_at_end;
    };

    // Process-wide map task_id -> snapshot (task ids are unique per process),
    // plus "the most recent backfill" per TaskRegistry (one per Server), so a
    // status read without a taskId can name the last run.
    class EmbedBackfillTracker
    {
    public:
        [[nodiscard]] static EmbedBackfillTracker& instance();

        void put(const Tasks::TaskRegistry* registry, EmbedBackfillSnapshot snapshot);
        void update(const std::string& task_id, const std::function<void(EmbedBackfillSnapshot&)>& mutate);
        [[nodiscard]] std::optional<EmbedBackfillSnapshot> get(const std::string& task_id) const;
        [[nodiscard]] std::optional<std::string> latest_task_id(const Tasks::TaskRegistry* registry) const;

    private:
        mutable std::mutex mutex_;
        std::vector<EmbedBackfillSnapshot> snapshots_;
        std::vector<std::pair<const Tasks::TaskRegistry*, std::string>> latest_;
    };

    // Rows of models other than `model` (any representation).
    [[nodiscard]] std::vector<Storage::EmbeddingModelRows> other_model_rows(
        const std::vector<Storage::EmbeddingModelRows>& all_rows, std::string_view model);

    struct EmbedBackfillJob
    {
        Storage::Database* db{};             // reads only (the shared reader connection)
        Storage::WriteQueue* write_queue{};  // required: every write goes through it
        std::mutex* db_mutex{};              // nullable (direct tests): taken around each READ only
        Vector::Store* store{};              // nullptr = Vector::default_store(); every vector read and write goes through it
        // The provider snapshot this job runs with from start to finish — the
        // holder's keep-alive. A reload while the job runs never swaps or
        // frees it under the job.
        std::shared_ptr<const Embedding::Provider> provider;
        Tasks::TaskRegistry* registry{};
        std::string task_id;
        std::stop_token cancel_token;
        std::string representation = "code";
        int batch_size = 32;

        // Test-only: called on the job thread after each committed chunk with
        // the 1-based number of chunks committed so far (deterministic
        // cancel-mid-run, same idea as DirectoryIndexJob's
        // test_after_resolve_chunk). Empty in production.
        std::function<void(std::size_t chunks_committed)> test_after_chunk;
    };

    // Runs the job to a terminal state on the CALLING thread (the start
    // function below runs it on a tracked std::jthread). Never throws past
    // its own boundary: any failure becomes registry->mark_failed + the
    // snapshot's `error`.
    void run_embed_backfill(EmbedBackfillJob job);

    struct EmbedBackfillStartRequest
    {
        Storage::Database* db{};
        Storage::WriteQueue* write_queue{};
        std::mutex* db_mutex{};
        Vector::Store* store{}; // nullptr = Vector::default_store()
        std::shared_ptr<const Embedding::Provider> provider;
        Tasks::TaskRegistry* registry{};
        std::optional<std::int64_t> creator_principal_id;
        std::string representation = "code";
        int batch_size = 32;
        // Takes ownership of the job's thread. Production hands it to a
        // registry the Server joins at shutdown BEFORE the WriteQueue stops
        // (Orchestrator::BuildJobRegistry::track_thread); a test keeps and
        // joins it itself. Required.
        std::function<void(std::jthread)> track_thread;
        std::function<void(std::size_t)> test_after_chunk;
    };

    struct EmbedBackfillStartResult
    {
        std::string task_id;
        bool already_running = false; // a backfill was already Working on this registry: its id, nothing new started
        EmbedBackfillSnapshot snapshot;
    };

    // Called on the request's own thread (a tool call or route, which holds
    // the dispatch mutex): reads the starting counts and other-model rows on
    // `db` directly, creates the Tasks entry (kind "embed"), records the
    // snapshot and spawns the job thread. Never touches the network. Refuses
    // without a provider, with batch_size outside [1, 256], or with no
    // track_thread.
    [[nodiscard]] std::expected<EmbedBackfillStartResult, Error> start_embed_backfill(EmbedBackfillStartRequest request);

    // The status read (no job needed): current model, pending per kind for
    // it, rows of other models, and the latest backfill on `registry`.
    struct EmbedBackfillStatus
    {
        bool provider_configured = false;
        std::string model;
        std::string representation;
        Storage::PendingEmbeddingCounts pending;
        std::vector<Storage::EmbeddingModelRows> other_model_rows;
        std::optional<EmbedBackfillSnapshot> latest;
        bool running = false;
    };

    [[nodiscard]] std::expected<EmbedBackfillStatus, Error> read_embed_backfill_status(
        Storage::Database& db,
        const Embedding::Provider* provider,
        const Tasks::TaskRegistry& registry,
        std::string_view representation = "code",
        Vector::Store* store = nullptr);

    // Purge — the POLICY half (Storage::purge_embeddings_for_models is
    // the deletion). Without `confirm` it is a dry run: answers what WOULD
    // be deleted and deletes nothing. With `confirm` it deletes only when
    //   - a provider is configured (its model is the one kept),
    //   - no backfill is running on `registry`,
    //   - nothing is pending for the current model (the backfill completed),
    //   - `models` is non-empty, names only models other than the current
    //     one that actually have rows, and
    //   - `expected_count` equals the number of rows those models hold now.
    // Every refusal deletes nothing and says why.
    struct EmbedPurgeRequest
    {
        bool confirm = false;
        std::vector<std::string> models;
        std::optional<std::int64_t> expected_count;
    };

    struct EmbedPurgePlan
    {
        std::string keep_model;
        std::vector<std::string> models; // other models with rows (dry run) / the models deleted (confirmed)
        std::int64_t count = 0;          // rows they hold (dry run) / rows deleted (confirmed)
        bool deleted = false;
        bool backfill_complete = false;
        Storage::PendingEmbeddingCounts pending;
    };

    // Performs the deletion: (models, keep_model, expected_count) ->
    // rows deleted. Implemented by the caller inside a WriteQueue job, over
    // Vector::Store::purge_model or Storage::purge_embeddings_for_models.
    using EmbedPurgeWrite = std::function<std::expected<std::int64_t, Error>(
        const std::vector<std::string>& models, std::string_view keep_model, std::int64_t expected_count)>;

    // Reads on `db` under the caller's own lock discipline; the deletion runs
    // through `run_write`, which the caller implements as a WriteQueue
    // submit(...).get() with its dispatch lock released (Mcp's
    // UnlockForSlowIo) — Indexing has no Mcp dependency to do that itself.
    [[nodiscard]] std::expected<EmbedPurgePlan, Error> plan_or_run_embed_purge(
        Storage::Database& db,
        const Embedding::Provider* provider,
        const Tasks::TaskRegistry& registry,
        const EmbedPurgeRequest& request,
        const EmbedPurgeWrite& run_write,
        std::string_view representation = "code",
        Vector::Store* store = nullptr);
} // namespace kaarne::Indexing
