// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// This was born as Tasks/SessionRegistry.hpp — ingest-upload scaffolding,
// filed next to TaskRegistry because both are "in-memory, nothing to resume
// across a restart." It lives here instead: sessions are
// not an ingest detail, they are "about sessions over the tools and
// access," and the future kaarne_delegate_work() (delegating
// tasks to local models, the differentiator ContextStream
// can't offer) will most likely rely on sessions to do that delegation.
// A general, principal-scoped, delegation-capable Session concept belongs
// in that future design, not retrofitted here from this one narrow use
// case — so this module keeps its honest, narrow name (IngestSession /
// IngestSessionRegistry: an upload's blob manifest and TTL, nothing
// more) and reserves `kaarne::Sessions` as the namespace the general
// concept will eventually grow into, alongside this one.

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace kaarne::Sessions
{
    // One entry from a negotiate call's manifest,
    // `[{path, blobId, byteLen}]`.
    struct ManifestEntry
    {
        std::string path;
        std::string blob_id;
        std::size_t byte_len{};
    };

    struct IngestSession
    {
        std::int64_t principal_id{};
        std::int64_t repo_id{};
        std::string repo_root; // canonical "workspace_slug/repo_key" — what run_remote_ingest passes to index_file
        std::vector<ManifestEntry> manifest;
        std::unordered_set<std::string> received_blob_ids;
        std::chrono::steady_clock::time_point deadline;
    };

    // In-memory-only, same "nothing meaningful to resume across a
    // restart" reasoning as TaskRegistry — a session is scaffolding for
    // one upload, not durable state. Unlike a taskId, a sessionId
    // authorizes writes into a workspace for its whole lifetime, so it
    // must be unguessable — see PrincipalStore's own std::random_device
    // token pattern, explicitly NOT TaskRegistry's mt19937 task-id
    // pattern, whose own comment says it isn't meant to resist guessing.
    class IngestSessionRegistry
    {
    public:
        // `ttl` is how long a session stays valid without upload activity
        // — also what negotiate reports back as `ttlMs`, honestly
        // ("ttlMs returned honestly," not a number invented for
        // display). The default is 15 minutes, refreshed per blob upload.
        explicit IngestSessionRegistry(std::chrono::milliseconds ttl = std::chrono::minutes(15));

        // Mints an unguessable session id, stores `session` under it with
        // a fresh deadline, and sweeps every already-expired session out
        // of the map first (reaping is applied from
        // day one): negotiate is the one
        // call site guaranteed to happen regularly enough to make this an
        // adequate sweep trigger on its own, no separate timer thread
        // needed.
        [[nodiscard]] std::string create(IngestSession session);

        // A copy of the session's current state, refreshing its deadline
        // to `now + ttl` in the same call — an upload in progress
        // shouldn't expire mid-transfer just because pushing the whole
        // manifest takes longer than one TTL window. nullopt for an
        // unknown OR expired session id — same indistinguishable-failure
        // convention as PrincipalStore::authenticate_token (a caller
        // can't do anything different for either case, so there's
        // nothing to leak by conflating them). Also sweeps expired
        // sessions first, same as create().
        [[nodiscard]] std::optional<IngestSession> touch(const std::string& session_id);

        // Records that `blob_id` has been received for this session.
        // False (not an error) for an unknown-or-expired session_id —
        // the blob route's caller decides what HTTP status that becomes.
        bool record_blob_received(const std::string& session_id, std::string blob_id);

        // Removes the session outright — commit calls this once the work
        // is actually enqueued (or once it fails validation), so a
        // sessionId can never be replayed to commit twice.
        void erase(const std::string& session_id);

        // What negotiate reports back as `ttlMs` — set once at
        // construction, never mutated, so no locking is needed to read it.
        [[nodiscard]] std::chrono::milliseconds ttl() const
        {
            return ttl_;
        }

    private:
        void sweep_expired_locked(); // caller must already hold mutex_

        std::mutex mutex_;
        std::chrono::milliseconds ttl_;
        std::unordered_map<std::string, IngestSession> sessions_;
    };
} // namespace kaarne::Sessions
