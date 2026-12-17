// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Indexing/RemoteIngestJob.hpp"

#include "kaarne/Indexing/DirectoryWalk.hpp"
#include "kaarne/Indexing/IndexConfig.hpp"
#include "kaarne/Storage/BlobStore.hpp"
#include "kaarne/Storage/Embeddings.hpp"
#include "kaarne/Storage/Retry.hpp"
#include "kaarne/Storage/WriteQueue.hpp"

#include <unordered_set>

namespace kaarne::Indexing
{
    std::expected<RemoteIngestPlan, Error> plan_remote_ingest(
        Storage::Database& db, std::string_view repo_root, const std::vector<Sessions::ManifestEntry>& manifest)
    {
        auto current = Storage::current_blob_ids(db, repo_root);
        if (!current)
        {
            return std::unexpected(current.error());
        }

        RemoteIngestPlan plan;

        std::unordered_set<std::string> manifest_paths;
        manifest_paths.reserve(manifest.size());
        for (const auto& entry : manifest)
        {
            // The hard dotfile rule and the secrets
            // denylist's name patterns, on the manifest's repo-relative
            // path. A refused entry is never indexed and does NOT count as
            // present, so a previously-indexed copy is forgotten below.
            if (classify_path_for_index(entry.path) != IndexRefusal::None)
            {
                plan.refused.push_back(entry.path);
                continue;
            }
            manifest_paths.insert(entry.path);
            auto it = current->find(entry.path);
            if (it == current->end() || it->second != entry.blob_id)
            {
                plan.to_index.push_back(entry);
            }
        }

        auto tracked = Storage::list_indexed_paths(db, repo_root);
        if (!tracked)
        {
            return std::unexpected(tracked.error());
        }
        for (auto& tracked_file : *tracked)
        {
            if (!manifest_paths.contains(tracked_file.path))
            {
                plan.deletions.push_back(std::move(tracked_file));
            }
        }

        return plan;
    }

    void run_remote_ingest(RemoteIngestJob job)
    {
        // Uses the same "shared instance, or a
        // direct retry_on_busy fallback for a direct-call test" shape as
        // DirectoryIndexJob.cpp's own submit_write (see its comment for why
        // the owning, thread-spawning WriteQueue can no longer be
        // constructed as a temporary wrapper over an externally-owned
        // `*job.db`).
        const auto submit_write = [&job](auto fn) {
            if (job.write_queue != nullptr)
            {
                return job.write_queue->submit(std::move(fn)).get();
            }
            return Storage::retry_on_busy([&]() { return fn(*job.db); });
        };

        bool cancelled = false;
        for (const auto& entry : job.plan.to_index)
        {
            // File-granular cancellation, same discipline as
            // run_directory_index: never mid-file, so a cancelled commit
            // always leaves a consistent prefix.
            if (job.cancel_token.stop_requested())
            {
                cancelled = true;
                break;
            }

            job.registry->set_current_file(job.task_id, entry.path);

            // Same per-file db-lock discipline as run_directory_index —
            // see DirectoryIndexJob.db_mutex's comment.
            const auto db_guard = job.db_mutex != nullptr ? std::unique_lock<std::mutex>(*job.db_mutex) : std::unique_lock<std::mutex>();
            auto content = Storage::read_blob(*job.db, entry.blob_id);
            if (!content)
            {
                job.registry->record_error(job.task_id, entry.path + ": " + content.error().message);
                job.registry->record_processed(job.task_id, false);
                continue;
            }
            if (!*content)
            {
                // Should be unreachable — negotiate/blob/commit only ever
                // names a blob_id the blob route already stored — but a
                // missing blob is a real, reportable failure for this one
                // file rather than a job-wide abort.
                job.registry->record_error(job.task_id, entry.path + ": blob " + entry.blob_id + " was never uploaded");
                job.registry->record_processed(job.task_id, false);
                continue;
            }

            // Defence in depth — the dot rule/name patterns again (a
            // hand-built plan), then the content sniff for config.json-like
            // files, before index_file ever sees the bytes.
            if (classify_content_for_index(entry.path, **content) != IndexRefusal::None)
            {
                job.registry->record_warning(job.task_id, entry.path + ": refused — hard dotfile rule / secrets denylist, not indexed");
                job.registry->record_processed(job.task_id, /*skipped=*/true);
                continue;
            }

            const std::string resolved_language = infer_language(entry.path);

            // index_file is an RW-hybrid -- runs whole,
            // inside one submit() job, under the same dispatch_mutex_
            // db_guard already holds for this file. (This writes against
            // job.db -- Server's general db_/WriteQueue connection --
            // never the separate ingest_db_ connection,
            // which only ever serves the raw blob upsert route.)
            auto result = submit_write([&](Storage::Database& db) {
                return Storage::index_file(db, job.repo_root, job.repo_root, entry.path, resolved_language, **content);
            });
            if (!result)
            {
                job.registry->record_error(job.task_id, entry.path + ": " + result.error().message);
                job.registry->record_processed(job.task_id, false);
                continue;
            }

            if (!result->gave_way.empty())
            {
                // index_file forgot a row kept as missing at this path (other content arrived there).
                job.registry->record_warning(job.task_id, result->gave_way);
            }

            if (result->analysis_mode == "text")
            {
                job.registry->record_warning(job.task_id, entry.path + ": " + result->classification_why);
            }

            if (job.provider != nullptr)
            {
                auto embedded = Storage::embed_symbols(
                    *job.db, *job.provider, "code", 32, result->file_id, job.pool, /*high_priority=*/false,
                    /*unlock_during_network_io=*/nullptr, /*note_unlocked_ms=*/{}, job.write_queue);
                if (!embedded)
                {
                    job.registry->record_error(job.task_id, entry.path + " (embedding): " + embedded.error().message);
                }
            }

            job.registry->record_processed(job.task_id, result->was_cached);
        }

        if (!cancelled)
        {
            for (const auto& deleted : job.plan.deletions)
            {
                if (job.cancel_token.stop_requested())
                {
                    cancelled = true;
                    break;
                }

                job.registry->set_current_file(job.task_id, deleted.path + " (removing — absent from the ingested manifest)");
                const auto db_guard = job.db_mutex != nullptr ? std::unique_lock<std::mutex>(*job.db_mutex) : std::unique_lock<std::mutex>();
                auto removed = submit_write([&](Storage::Database& db) { return Storage::forget_deleted_file(db, deleted.file_id); });
                if (!removed)
                {
                    job.registry->record_error(job.task_id, deleted.path + " (cleanup): " + removed.error().message);
                }
                job.registry->record_processed(job.task_id, false);
            }
        }

        if (cancelled)
        {
            job.registry->mark_cancelled(job.task_id);
        }
        else
        {
            // One acquisition for the whole-repo passes — same shape as
            // run_directory_index's tail.
            const auto db_guard = job.db_mutex != nullptr ? std::unique_lock<std::mutex>(*job.db_mutex) : std::unique_lock<std::mutex>();
            job.registry->set_current_file(job.task_id, "(resolving declaration/definition pairs)");
            // resolve_entity_ids is an RW-hybrid (a real prior
            // TOCTOU hazard) -- runs whole,
            // inside one submit() job.
            auto resolved = submit_write([&](Storage::Database& db) { return Storage::resolve_entity_ids(db, job.repo_root); });
            if (!resolved)
            {
                job.registry->record_error(job.task_id, "resolve_entity_ids: " + resolved.error().message);
            }

            // Same reasoning as DirectoryIndexJob's own
            // pairing: this only makes sense once a complete pass over
            // the repo has landed, so it runs here too, after
            // resolve_entity_ids.
            job.registry->set_current_file(job.task_id, "(resolving call edges)");
            auto calls_resolved = submit_write([&](Storage::Database& db) { return Storage::resolve_call_edges(db, job.repo_root); });
            if (!calls_resolved)
            {
                job.registry->record_error(job.task_id, "resolve_call_edges: " + calls_resolved.error().message);
            }

            // Same ordering reasoning as resolve_call_edges
            // just above.
            job.registry->set_current_file(job.task_id, "(resolving inherits edges)");
            auto inherits_resolved =
                submit_write([&](Storage::Database& db) { return Storage::resolve_inherits_edges(db, job.repo_root); });
            if (!inherits_resolved)
            {
                job.registry->record_error(job.task_id, "resolve_inherits_edges: " + inherits_resolved.error().message);
            }

            // Same ordering reasoning as resolve_call_edges/
            // resolve_inherits_edges above (Java only).
            job.registry->set_current_file(job.task_id, "(resolving import edges)");
            auto imports_resolved =
                submit_write([&](Storage::Database& db) { return Storage::resolve_import_edges(db, job.repo_root); });
            if (!imports_resolved)
            {
                job.registry->record_error(job.task_id, "resolve_import_edges: " + imports_resolved.error().message);
            }

            job.registry->finish(job.task_id);
        }
    }
} // namespace kaarne::Indexing
