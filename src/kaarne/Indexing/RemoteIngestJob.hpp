// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

#include "kaarne/Embedding/Provider.hpp"
#include "kaarne/Error.hpp"
#include "kaarne/Storage/Database.hpp"
#include "kaarne/Sessions/IngestSessionRegistry.hpp"
#include "kaarne/Storage/SymbolStore.hpp"
#include "kaarne/Tasks/TaskRegistry.hpp"

#include <expected>
#include <mutex>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

// Same forward-declare-only reasoning as DirectoryIndexJob.hpp.
namespace Threadix
{
    class Threadpool;
} // namespace Threadix

// Same forward-declare-only reasoning as DirectoryIndexJob.hpp's own
// Storage::WriteQueue forward declaration.
namespace kaarne::Storage
{
    class WriteQueue;
} // namespace kaarne::Storage

namespace kaarne::Indexing
{
    // What a commit call would actually do, computed synchronously — the
    // remote-ingest counterpart to plan_directory_index. Diffs the
    // session's manifest against Storage::current_blob_ids(repo_root): a
    // manifest entry whose path is new, or whose blob_id differs from what
    // this repo currently has on file, needs (re-)indexing; any currently-
    // tracked path ABSENT from the manifest no longer exists in the
    // uploader's tree and is a deletion, the same "absence means deleted"
    // reasoning plan_directory_index already uses against a fresh
    // filesystem walk.
    //
    // A manifest path
    // with a dot-prefixed component or a denylisted secret name is never
    // indexed — it lands in `refused` and is treated as absent (a
    // previously-indexed copy becomes a deletion). run_remote_ingest also
    // re-checks each entry and sniffs config.json-like content before
    // index_file.
    struct RemoteIngestPlan
    {
        std::vector<Sessions::ManifestEntry> to_index;
        std::vector<Storage::TrackedFile> deletions;
        std::vector<std::string> refused;
    };

    [[nodiscard]] std::expected<RemoteIngestPlan, Error> plan_remote_ingest(
        Storage::Database& db, std::string_view repo_root, const std::vector<Sessions::ManifestEntry>& manifest);

    // Everything the ingest worker thread needs to run one commit — same
    // ownership/lifetime shape as Indexing::DirectoryIndexJob: `db`/
    // `provider`/`pool`/`registry` are raw, non-owning pointers, safe only
    // because Server's ingest worker thread is joined before any of what
    // it points to is torn down (same invariant DirectoryIndexJob's own
    // comment names, now shared by a second background consumer).
    struct RemoteIngestJob
    {
        Storage::Database* db{};

        // The process's
        // ONE shared Storage::WriteQueue (Server::write_queue()), same
        // reasoning/fallback as DirectoryIndexJob::write_queue -- nullptr
        // falls back to a locally-scoped WriteQueue over `db` for each
        // call (today only reachable from a direct-call test; every real
        // enqueue_ingest_job call site sets this).
        Storage::WriteQueue* write_queue{};
        const Embedding::Provider* provider{};
        Threadix::Threadpool* pool{};
        Tasks::TaskRegistry* registry{};
        std::string task_id;
        std::stop_token cancel_token;
        std::string repo_root; // canonical "workspace_slug/repo_key" — passed to index_file/resolve_entity_ids verbatim
        RemoteIngestPlan plan;

        // Same contract as DirectoryIndexJob.db_mutex — the runner takes
        // the db serialization lock per file / per whole-repo pass.
        // nullptr (direct-call tests) means no locking.
        std::mutex* db_mutex{};
    };

    // The commit job body: for each `job.plan.to_index` entry, reads its
    // content back out of the `blob` table (already uploaded and
    // hash-verified by the blob route — never re-verified here) and calls
    // the same Storage::index_file DirectoryIndexJob's run_directory_index
    // uses, with the language inferred from the manifest path exactly like
    // a local walk infers it from a filesystem path. Then applies
    // `job.plan.deletions` via forget_deleted_file, then
    // resolve_entity_ids once for the whole repo — same three-phase shape
    // as run_directory_index, same TaskRegistry progress reporting, so
    // `task_status` needs no changes to also work for ingest commits.
    void run_remote_ingest(RemoteIngestJob job);
} // namespace kaarne::Indexing
