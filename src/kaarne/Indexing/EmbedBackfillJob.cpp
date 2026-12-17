// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Indexing/EmbedBackfillJob.hpp"

#include "kaarne/Storage/WriteQueue.hpp"
#include "kaarne/Vector/Store.hpp"

#include <algorithm>
#include <array>
#include <exception>
#include <set>
#include <utility>

namespace kaarne::Indexing
{
    namespace
    {
        constexpr int kMaxBatchSize = 256;
        // A pass walks every family once with a keyset cursor; rows created
        // behind the cursor while it ran (by the per-file indexer, remember,
        // work) are picked up by the next pass. Bounded: a pass that inserts
        // nothing ends the job.
        constexpr int kMaxPasses = 3;

        [[nodiscard]] std::unique_lock<std::mutex> lock_reads(std::mutex* db_mutex)
        {
            return db_mutex != nullptr ? std::unique_lock<std::mutex>(*db_mutex) : std::unique_lock<std::mutex>();
        }

        [[nodiscard]] EmbedBackfillKindProgress& progress_for(EmbedBackfillSnapshot& snapshot, Storage::EmbedOwnerFamily family)
        {
            switch (family)
            {
            case Storage::EmbedOwnerFamily::Symbol:
                return snapshot.symbol;
            case Storage::EmbedOwnerFamily::Memory:
                return snapshot.memory;
            case Storage::EmbedOwnerFamily::Work:
                return snapshot.work;
            }
            return snapshot.symbol; // unreachable
        }
    } // namespace

    EmbedBackfillTracker& EmbedBackfillTracker::instance()
    {
        static EmbedBackfillTracker tracker;
        return tracker;
    }

    void EmbedBackfillTracker::put(const Tasks::TaskRegistry* registry, EmbedBackfillSnapshot snapshot)
    {
        const std::lock_guard lock(mutex_);
        const std::string task_id = snapshot.task_id;
        snapshots_.push_back(std::move(snapshot));
        for (auto& [owner, latest] : latest_)
        {
            if (owner == registry)
            {
                latest = task_id;
                return;
            }
        }
        latest_.emplace_back(registry, task_id);
    }

    void EmbedBackfillTracker::update(const std::string& task_id, const std::function<void(EmbedBackfillSnapshot&)>& mutate)
    {
        const std::lock_guard lock(mutex_);
        for (auto& snapshot : snapshots_)
        {
            if (snapshot.task_id == task_id)
            {
                mutate(snapshot);
                return;
            }
        }
    }

    std::optional<EmbedBackfillSnapshot> EmbedBackfillTracker::get(const std::string& task_id) const
    {
        const std::lock_guard lock(mutex_);
        for (const auto& snapshot : snapshots_)
        {
            if (snapshot.task_id == task_id)
            {
                return snapshot;
            }
        }
        return std::nullopt;
    }

    std::optional<std::string> EmbedBackfillTracker::latest_task_id(const Tasks::TaskRegistry* registry) const
    {
        const std::lock_guard lock(mutex_);
        for (const auto& [owner, latest] : latest_)
        {
            if (owner == registry)
            {
                return latest;
            }
        }
        return std::nullopt;
    }

    std::vector<Storage::EmbeddingModelRows> other_model_rows(const std::vector<Storage::EmbeddingModelRows>& all_rows, std::string_view model)
    {
        std::vector<Storage::EmbeddingModelRows> out;
        for (const auto& row : all_rows)
        {
            if (row.model != model)
            {
                out.push_back(row);
            }
        }
        return out;
    }

    void run_embed_backfill(EmbedBackfillJob job)
    {
        auto& tracker = EmbedBackfillTracker::instance();
        const std::string model(job.provider->model());
        Vector::Store& store = job.store != nullptr ? *job.store : Vector::default_store();

        // End-of-job reads (pending for this model, other models' rows) —
        // best effort: a failed read leaves the start-time values in place.
        const auto end_with = [&](std::string state, std::string error) {
            std::optional<Storage::PendingEmbeddingCounts> pending_at_end;
            std::optional<std::vector<Storage::EmbeddingModelRows>> others;
            {
                const auto guard = lock_reads(job.db_mutex);
                if (auto pending = store.count_pending(*job.db, job.representation, model))
                {
                    pending_at_end = *pending;
                }
                if (auto rows = store.list_models(*job.db))
                {
                    others = other_model_rows(*rows, model);
                }
            }
            tracker.update(job.task_id, [&](EmbedBackfillSnapshot& snapshot) {
                snapshot.state = std::move(state);
                snapshot.error = error;
                snapshot.current_kind.clear();
                snapshot.pending_at_end = pending_at_end;
                if (others)
                {
                    snapshot.other_model_rows = std::move(*others);
                }
            });
        };

        try
        {
            std::size_t chunks_committed = 0;
            std::int64_t committed_rows = 0;
            constexpr std::array kFamilies{
                Storage::EmbedOwnerFamily::Symbol, Storage::EmbedOwnerFamily::Memory, Storage::EmbedOwnerFamily::Work};

            for (int pass = 0; pass < kMaxPasses; ++pass)
            {
                std::int64_t inserted_this_pass = 0;
                for (const auto family : kFamilies)
                {
                    const std::string kind_name(Storage::embed_owner_family_name(family));
                    tracker.update(job.task_id, [&](EmbedBackfillSnapshot& snapshot) { snapshot.current_kind = kind_name; });
                    job.registry->set_current_file(job.task_id, kind_name);

                    std::string after_kind;
                    std::string after_id;
                    while (true)
                    {
                        if (job.cancel_token.stop_requested())
                        {
                            end_with("cancelled", {});
                            job.registry->mark_cancelled(job.task_id);
                            return;
                        }

                        // READ — under the shared reader connection's lock,
                        // released before anything slow happens.
                        std::expected<Storage::EmbeddingChunk, Error> chunk;
                        {
                            const auto guard = lock_reads(job.db_mutex);
                            chunk = store.collect_pending(*job.db, family, job.representation, model, job.batch_size, after_kind, after_id);
                        }
                        if (!chunk)
                        {
                            const std::string message = "embed backfill: reading pending " + kind_name + " rows failed: " + chunk.error().message;
                            end_with("failed", message);
                            job.registry->mark_failed(job.task_id, message);
                            return;
                        }
                        if (chunk->empty())
                        {
                            break;
                        }

                        // NETWORK — no lock held: not db_mutex (released
                        // above), not a WriteQueue job (not submitted yet).
                        std::vector<std::string_view> views(chunk->texts.begin(), chunk->texts.end());
                        auto vectors = job.provider->embed(views);
                        if (!vectors)
                        {
                            const std::string message = "embed backfill: the provider failed on a batch of " + std::to_string(chunk->size()) +
                                " " + kind_name + " row(s): " + vectors.error().message + " — nothing of that batch was written; " +
                                std::to_string(committed_rows) + " row(s) in " + std::to_string(chunks_committed) +
                                " earlier batch(es) are committed; start the backfill again to resume";
                            end_with("failed", message);
                            job.registry->mark_failed(job.task_id, message);
                            return;
                        }

                        // WRITE — one WriteQueue job, one transaction: the
                        // whole batch or nothing. Awaited with no lock held.
                        const auto keys = Vector::keys_for_chunk(*chunk, job.representation, model);
                        auto written = job.write_queue
                                           ->submit([&store, &keys, &vectors](Storage::Database& write_db) {
                                               return store.upsert(write_db, keys, *vectors);
                                           })
                                           .get();
                        if (!written)
                        {
                            const std::string message = "embed backfill: writing a batch of " + std::to_string(chunk->size()) + " " + kind_name +
                                " row(s) failed: " + written.error().message + " — nothing of that batch was written; start the backfill again to resume";
                            end_with("failed", message);
                            job.registry->mark_failed(job.task_id, message);
                            return;
                        }

                        after_kind = chunk->owner_kinds.back();
                        after_id = chunk->owner_ids.back();
                        ++chunks_committed;
                        committed_rows += *written;
                        inserted_this_pass += *written;
                        tracker.update(job.task_id, [&](EmbedBackfillSnapshot& snapshot) {
                            progress_for(snapshot, family).embedded += *written;
                            snapshot.chunks_committed = static_cast<std::int64_t>(chunks_committed);
                        });
                        for (int i = 0; i < *written; ++i)
                        {
                            job.registry->record_processed(job.task_id, /*skipped=*/false);
                        }
                        if (job.test_after_chunk)
                        {
                            job.test_after_chunk(chunks_committed);
                        }
                    }
                }

                std::expected<Storage::PendingEmbeddingCounts, Error> pending;
                {
                    const auto guard = lock_reads(job.db_mutex);
                    pending = store.count_pending(*job.db, job.representation, model);
                }
                if (!pending)
                {
                    const std::string message = "embed backfill: counting pending rows failed: " + pending.error().message;
                    end_with("failed", message);
                    job.registry->mark_failed(job.task_id, message);
                    return;
                }
                if (pending->total() == 0 || inserted_this_pass == 0)
                {
                    break;
                }
            }

            end_with("completed", {});
            const auto snapshot = tracker.get(job.task_id);
            if (snapshot && snapshot->pending_at_end && snapshot->pending_at_end->total() > 0)
            {
                job.registry->record_warning(
                    job.task_id, std::to_string(snapshot->pending_at_end->total()) +
                        " row(s) still pending for model \"" + model + "\" (created while the backfill ran) — start it again to embed them");
                job.registry->finish(job.task_id);
            }
            else
            {
                job.registry->mark_completed(job.task_id);
            }
        }
        catch (const std::exception& ex)
        {
            const std::string message = std::string("embed backfill: unexpected exception: ") + ex.what();
            tracker.update(job.task_id, [&](EmbedBackfillSnapshot& snapshot) {
                snapshot.state = "failed";
                snapshot.error = message;
                snapshot.current_kind.clear();
            });
            job.registry->mark_failed(job.task_id, message);
        }
    }

    std::expected<EmbedBackfillStartResult, Error> start_embed_backfill(EmbedBackfillStartRequest request)
    {
        if (!request.provider)
        {
            return std::unexpected(Error{
                .code = kEmbedBackfillRefused,
                .message = "no embedding provider is configured — set the `embeddings` role (Settings) or KAARNE_EMBEDDING_* and reload, "
                           "then start the backfill"});
        }
        if (request.batch_size < 1 || request.batch_size > kMaxBatchSize)
        {
            return std::unexpected(Error{.code = kEmbedBackfillRefused, .message = "batchSize must be between 1 and " + std::to_string(kMaxBatchSize)});
        }
        if (request.db == nullptr || request.write_queue == nullptr || request.registry == nullptr || !request.track_thread)
        {
            return std::unexpected(Error{.code = kEmbedBackfillRefused, .message = "start_embed_backfill: db, write_queue, registry and track_thread are required"});
        }

        auto& tracker = EmbedBackfillTracker::instance();
        for (const auto& active : request.registry->list_active())
        {
            if (active.progress.kind == "embed")
            {
                EmbedBackfillStartResult result;
                result.task_id = active.id;
                result.already_running = true;
                if (auto snapshot = tracker.get(active.id))
                {
                    result.snapshot = *snapshot;
                }
                return result;
            }
        }

        const std::string model(request.provider->model());
        Vector::Store& store = request.store != nullptr ? *request.store : Vector::default_store();
        auto pending = store.count_pending(*request.db, request.representation, model);
        if (!pending)
        {
            return std::unexpected(pending.error());
        }
        auto rows = store.list_models(*request.db);
        if (!rows)
        {
            return std::unexpected(rows.error());
        }

        const std::string task_id = request.registry->create_task(
            "embed backfill (model " + model + ", representation " + request.representation + ")",
            static_cast<std::size_t>(pending->total()), request.creator_principal_id, /*kind=*/"embed", /*repo=*/{});

        EmbedBackfillSnapshot snapshot;
        snapshot.task_id = task_id;
        snapshot.model = model;
        snapshot.representation = request.representation;
        snapshot.batch_size = request.batch_size;
        snapshot.state = "working";
        snapshot.symbol.pending_at_start = pending->symbol;
        snapshot.memory.pending_at_start = pending->memory;
        snapshot.work.pending_at_start = pending->work;
        snapshot.other_model_rows = other_model_rows(*rows, model);
        tracker.put(request.registry, snapshot);

        EmbedBackfillJob job;
        job.db = request.db;
        job.write_queue = request.write_queue;
        job.db_mutex = request.db_mutex;
        job.store = &store;
        job.provider = request.provider;
        job.registry = request.registry;
        job.task_id = task_id;
        job.cancel_token = request.registry->stop_token_for(task_id);
        job.representation = request.representation;
        job.batch_size = request.batch_size;
        job.test_after_chunk = std::move(request.test_after_chunk);

        request.track_thread(std::jthread(run_embed_backfill, std::move(job)));

        EmbedBackfillStartResult result;
        result.task_id = task_id;
        result.snapshot = std::move(snapshot);
        return result;
    }

    std::expected<EmbedBackfillStatus, Error> read_embed_backfill_status(
        Storage::Database& db, const Embedding::Provider* provider, const Tasks::TaskRegistry& registry, std::string_view representation, Vector::Store* store)
    {
        Vector::Store& vectors = store != nullptr ? *store : Vector::default_store();
        EmbedBackfillStatus status;
        status.representation = std::string(representation);
        status.provider_configured = provider != nullptr;
        if (provider != nullptr)
        {
            status.model = std::string(provider->model());
            auto pending = vectors.count_pending(db, representation, status.model);
            if (!pending)
            {
                return std::unexpected(pending.error());
            }
            status.pending = *pending;
        }
        auto rows = vectors.list_models(db);
        if (!rows)
        {
            return std::unexpected(rows.error());
        }
        // No provider: every stored row is "another model" relative to nothing
        // — report them all so the caller sees what exists.
        status.other_model_rows = provider != nullptr ? other_model_rows(*rows, status.model) : *rows;

        auto& tracker = EmbedBackfillTracker::instance();
        for (const auto& active : registry.list_active())
        {
            if (active.progress.kind == "embed")
            {
                status.running = true;
                status.latest = tracker.get(active.id);
                return status;
            }
        }
        if (auto latest_id = tracker.latest_task_id(&registry))
        {
            if (registry.get(*latest_id).has_value())
            {
                status.latest = tracker.get(*latest_id);
            }
        }
        return status;
    }

    std::expected<EmbedPurgePlan, Error> plan_or_run_embed_purge(
        Storage::Database& db,
        const Embedding::Provider* provider,
        const Tasks::TaskRegistry& registry,
        const EmbedPurgeRequest& request,
        const EmbedPurgeWrite& run_write,
        std::string_view representation,
        Vector::Store* store)
    {
        if (provider == nullptr)
        {
            return std::unexpected(Error{
                .code = kEmbedBackfillRefused,
                .message = "embed purge: no embedding provider is configured, so there is no current model to keep — nothing deleted"});
        }
        auto status = read_embed_backfill_status(db, provider, registry, representation, store);
        if (!status)
        {
            return std::unexpected(status.error());
        }

        EmbedPurgePlan plan;
        plan.keep_model = status->model;
        plan.pending = status->pending;
        plan.backfill_complete = !status->running && status->pending.total() == 0;

        std::set<std::string> present_models;
        for (const auto& row : status->other_model_rows)
        {
            present_models.insert(row.model);
        }

        if (!request.confirm)
        {
            plan.models.assign(present_models.begin(), present_models.end());
            for (const auto& row : status->other_model_rows)
            {
                plan.count += row.count;
            }
            return plan; // dry run: nothing deleted
        }

        if (status->running)
        {
            return std::unexpected(Error{.code = kEmbedBackfillRefused, .message = "embed purge refused: a backfill is still running — nothing deleted"});
        }
        if (status->pending.total() > 0)
        {
            return std::unexpected(Error{
                .code = kEmbedBackfillRefused,
                .message = "embed purge refused: the backfill for the current model \"" + status->model + "\" is not complete (" +
                    std::to_string(status->pending.total()) + " row(s) still pending: " + std::to_string(status->pending.symbol) + " symbol, " +
                    std::to_string(status->pending.memory) + " memory, " + std::to_string(status->pending.work) +
                    " work) — run index(action=\"embed\") to completion first; nothing deleted"});
        }
        if (request.models.empty())
        {
            return std::unexpected(Error{.code = kEmbedBackfillRefused, .message = "embed purge refused: `models` must name the other model(s) to delete — nothing deleted"});
        }
        std::set<std::string> requested(request.models.begin(), request.models.end());
        std::int64_t count = 0;
        for (const auto& model : requested)
        {
            if (model == status->model)
            {
                return std::unexpected(Error{
                    .code = kEmbedBackfillRefused, .message = "embed purge refused: \"" + model + "\" is the current model; its rows are never purged — nothing deleted"});
            }
            if (!present_models.contains(model))
            {
                return std::unexpected(Error{.code = kEmbedBackfillRefused, .message = "embed purge refused: no embedding rows exist for model \"" + model + "\" — nothing deleted"});
            }
        }
        for (const auto& row : status->other_model_rows)
        {
            if (requested.contains(row.model))
            {
                count += row.count;
            }
        }
        if (!request.expected_count.has_value() || *request.expected_count != count)
        {
            return std::unexpected(Error{
                .code = kEmbedBackfillRefused,
                .message = "embed purge refused: `expectedCount` must equal the " + std::to_string(count) +
                    " row(s) the named model(s) hold now (got " +
                    (request.expected_count ? std::to_string(*request.expected_count) : std::string("none")) + ") — nothing deleted"});
        }

        const std::vector<std::string> models(requested.begin(), requested.end());
        // `count` travels with the write: the deletion re-counts inside its
        // own transaction and refuses if anything changed since this read.
        auto deleted = run_write(models, status->model, count);
        if (!deleted)
        {
            return std::unexpected(deleted.error());
        }
        plan.models = models;
        plan.count = *deleted;
        plan.deleted = true;
        return plan;
    }
} // namespace kaarne::Indexing
