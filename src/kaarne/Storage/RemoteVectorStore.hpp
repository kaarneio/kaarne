// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

#include "kaarne/Storage/MainDbVectorStore.hpp"
#include "kaarne/Storage/Search.hpp"
#include "kaarne/Vector/Store.hpp"

#include <chrono>
#include <cstdint>
#include <expected>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

// Backend 3, a hosted vector API
// (Turbopuffer-shaped: namespaces, upsert/delete rows, ANN query), behind the
// Vector::Store seam. Off by default and opt-in per instance (the instance's
// vector_store setting). docs/vector-store-remote.md is the operator's note.
//
// PRIVACY: a request carries vectors and the owner's
// opaque id, nothing else. No text, no attributes, no filters, and no
// server-side embedding. The owner kind and representation go into the
// namespace name, so a query needs no filter. The API key is read from the env
// var the setting NAMES, when a request is sent. It is never stored, and it is
// redacted from every error text.
//
// THE SOURCE OF TRUTH STAYS `embedding`. Writes are MainDbVectorStore's.
// While vector_store=remote, an outbox (kaarne_vector_outbox, created lazily,
// no schema step) is kept by AFTER INSERT/UPDATE/DELETE triggers ON embedding,
// so every writer is captured in its own transaction. A pump outside every
// lock sends the outbox and then clears what it sent (run_remote_vector_sync).
//
// RANKING: the remote answers candidate ids only. Every candidate is rescored
// locally (MainDbVectorStore over those ids), so the cosines and the tie order
// are the main store's. The remote's top-N is used only when it settles the
// top k (see RemoteVectorStore::top_k). Otherwise the exact main scan answers.
// Any misconfiguration or failure also means the main backend, with a named
// reason.
//
// NO NETWORK UNDER A LOCK: a store method never sends a request when it was
// built with a prefetch (the search path). The search tool and GET /api/search
// prefetch the candidates with dispatch_mutex_ released, after they embed the
// query, then search through a RemoteVectorStore that holds that prefetch.
namespace kaarne::Storage
{
    class WriteQueue;

    inline constexpr std::string_view kVectorStoreMain = "main";
    inline constexpr std::string_view kVectorStorePgVector = "pgvector";
    inline constexpr std::string_view kVectorStoreRemote = "remote";

    // The instance setting (kaarne_meta rows, no schema step). An absent
    // row reads as the default: main, no URL, no key env name.
    struct VectorStoreSetting
    {
        std::string mode = std::string(kVectorStoreMain);
        std::string remote_url;     // http://127.0.0.1:<port> or https://host (no path)
        std::string remote_key_env; // the NAME of the env var holding the API key
    };

    struct VectorStoreSettingUpdate
    {
        std::optional<std::string> mode;
        std::optional<std::string> remote_url;
        std::optional<std::string> remote_key_env;
    };

    [[nodiscard]] std::expected<VectorStoreSetting, Error> get_instance_vector_store(Database& db);

    // Sparse update on a write connection, as one unit. Refused (nothing written):
    // an unknown mode; a URL that is not http(s)://host[:port], or plain http to a
    // host that is not loopback; a key env name that is not [A-Za-z_][A-Za-z0-9_]*
    // or names one of Kaarne's own variables (KAARNE_*); mode=remote
    // without both a URL and a key env name. Moving to remote builds the outbox,
    // queues every existing vector, and starts a fresh namespace family (a new
    // instance key). A URL change while remote does the same. Moving away from
    // remote drops the outbox and its triggers.
    [[nodiscard]] std::expected<VectorStoreSetting, Error> set_instance_vector_store(Database& write_db, const VectorStoreSettingUpdate& update);

    // What a remote request needs. Never holds the key itself.
    struct RemoteVectorConfig
    {
        std::string base_url;
        std::string key_env;
        std::string instance_key; // names this instance's namespaces
        int connect_timeout_ms = 2000;
        int read_timeout_ms = 5000;
    };

    // The remote backend for `db`, or why not: the setting is not remote, the URL
    // or key env name is missing, the env var is unset or empty, https on a build
    // without TLS, a storage backend other than SQLite, or no outbox. One read
    // of kaarne_meta and sqlite_master plus one getenv. Nothing is sent.
    struct RemoteVectorResolution
    {
        std::optional<RemoteVectorConfig> config;
        std::string reason;     // why config is empty; a description when it is not
        bool requested = false; // the setting says remote: an empty config is then a fallback to report
    };
    [[nodiscard]] RemoteVectorResolution resolve_remote_vector_store(Database& db);

    // `kaarne-<instance>-<model>-<hash>-<owner_kind>-<representation>-d<dim>`:
    // per instance and model, with kind, representation and dimension making it
    // single-purpose. Turbopuffer's alphabet, at most 128 characters.
    [[nodiscard]] std::string remote_vector_namespace(
        std::string_view instance_key, std::string_view model, std::string_view owner_kind, std::string_view representation, std::size_t dim);

    // Whether a row can be ranked remotely: an id the API takes as a string id
    // (1..64 printable ASCII characters), a finite and nonzero vector. Any other
    // row is never sent. It stays ranked by the exact main scan (it scores 0 or
    // is outranked, see top_k).
    [[nodiscard]] bool remote_vector_sendable(std::string_view owner_id, std::span<const float> vector);

    struct RemoteRow
    {
        std::string id;
        double dist = 0; // cosine distance, 1 - cosine
    };

    // The HTTP side. Network only: no database, no lock.
    class RemoteVectorClient
    {
    public:
        explicit RemoteVectorClient(RemoteVectorConfig config);

        [[nodiscard]] const RemoteVectorConfig& config() const
        {
            return config_;
        }

        // POST /v2/namespaces/<ns>: upsert_rows [{id, vector}] and deletes [id].
        [[nodiscard]] std::expected<void, Error> write(
            std::string_view ns, std::span<const std::pair<std::string, std::vector<float>>> upserts, std::span<const std::string> deletes) const;

        // POST /v2/namespaces/<ns>/query: rank_by vector ANN, top_k. A namespace
        // the server does not know (404) answers no rows.
        [[nodiscard]] std::expected<std::vector<RemoteRow>, Error> query(std::string_view ns, std::span<const float> query, int top_k) const;

    private:
        RemoteVectorConfig config_;
    };

    // ---- outbox (SQLite) -------------------------------------------------------

    [[nodiscard]] std::expected<bool, Error> remote_outbox_ready(Database& db);
    [[nodiscard]] std::expected<std::int64_t, Error> count_remote_outbox(Database& db);

    // One bounded batch: the oldest outbox rows, resolved against `embedding`
    // as it is now. A key whose row exists is an upsert of its current vector.
    // A key whose row is gone, or moved to another dimension, is a delete in
    // the namespace it was in. Read only.
    struct RemoteOutboxBatch
    {
        std::int64_t max_seq = 0;        // 0 = empty
        std::int64_t outbox_rows = 0;
        std::map<std::string, std::vector<std::pair<std::string, std::vector<float>>>> upserts; // ns -> rows
        std::map<std::string, std::vector<std::string>> deletes;                                // ns -> ids
        std::int64_t skipped = 0; // rows that can never be ranked remotely (remote_vector_sendable)
    };
    [[nodiscard]] std::expected<RemoteOutboxBatch, Error> collect_remote_outbox(Database& db, std::string_view instance_key, int max_rows);

    // Network only. All of the batch or an error. A partial send is retried in
    // full: an upsert or a delete is idempotent.
    [[nodiscard]] std::expected<void, Error> send_remote_outbox(const RemoteVectorClient& client, const RemoteOutboxBatch& batch);

    // Clears the rows the batch covered (seq <= max_seq) on a write connection.
    [[nodiscard]] std::expected<std::int64_t, Error> ack_remote_outbox(Database& write_db, std::int64_t max_seq);

    struct RemoteSyncReport
    {
        std::int64_t batches = 0;
        std::int64_t outbox_rows = 0;
        std::int64_t upserted = 0;
        std::int64_t deleted = 0;
        std::int64_t skipped = 0;
    };

    // Collect, send, ack until the outbox is empty, on one connection with no
    // other user (tests, ops). A send failure stops it, and the outbox keeps
    // that batch.
    [[nodiscard]] std::expected<RemoteSyncReport, Error> sync_remote_vectors_once(
        Database& db, const RemoteVectorClient& client, int max_rows = 256);

    // The daemon's pump (Server, dashboard process only): every interval, a
    // WriteQueue job resolves the setting and collects a batch, the batch is
    // sent with no lock held, and a second job acks it. It backs off on failure
    // (doubling, at most 5 minutes) and logs the reason (the key redacted).
    // `write_queue` must outlive the thread. Server joins it before it drains
    // the queue. `idle` is the wait between ticks with nothing to send
    // (kRemoteVectorSyncIdle in the daemon; tests pass a short one).
    inline constexpr std::chrono::milliseconds kRemoteVectorSyncIdle{5000};
    void run_remote_vector_sync(std::stop_token stop_token, WriteQueue* write_queue, std::chrono::milliseconds idle);

    // ---- search ------------------------------------------------------------------

    // The remote candidates of one query, fetched ahead of a search (network only).
    struct RemoteCandidates
    {
        std::vector<std::string> ids;
        bool full_page = false; // as many rows as asked: there may be more
        double floor_cosine = 0; // 1 - the last row's distance
    };

    struct RemotePrefetch
    {
        std::string model;
        std::string representation;
        std::vector<float> query;
        int top_k = 0;
        std::map<std::string, RemoteCandidates, std::less<>> by_kind;
        std::string failure; // non-empty: the prefetch failed, the store answers from main
    };

    inline constexpr int kRemotePrefetchTopK = 256;

    // One query per owner kind, stopping at the first failure.
    [[nodiscard]] std::shared_ptr<const RemotePrefetch> prefetch_remote_candidates(const RemoteVectorClient& client,
        std::string_view model,
        std::string_view representation,
        std::span<const float> query,
        std::span<const std::string_view> owner_kinds,
        int top_k = kRemotePrefetchTopK);

    struct RemoteVectorOptions
    {
        // top_k may send a query itself. The search path turns it off: the
        // store then uses only its prefetch.
        bool network_in_top_k = true;
        // Rows still in the outbox (written, not yet sent) join the candidates.
        bool merge_pending = true;
        int fetch_margin = 16;
        int max_fetch = 1000;
    };

    // A candidate whose score is within this of the page floor might have a
    // neighbour past the page (float rounding between the two sides).
    inline constexpr double kRemoteFloorEpsilon = 1e-4;

    // More pending outbox rows than this for one (kind, representation, model):
    // the pump is still catching up, and top_k answers with the exact main scan.
    inline constexpr std::size_t kRemoteMaxPendingMerge = 1000;

    class RemoteVectorStore final : public Vector::Store
    {
    public:
        explicit RemoteVectorStore(
            RemoteVectorConfig config, RemoteVectorOptions options = {}, std::shared_ptr<const RemotePrefetch> prefetch = nullptr);

        // The latest reason a top_k answered from the main backend because of a
        // failure or a missing prefetch (never cleared). Empty when none did; the
        // exact scan that settles a top k the candidates cannot is not a failure.
        [[nodiscard]] std::string fallback_reason() const;
        // How many top_k calls used remote candidates.
        [[nodiscard]] int remote_answers() const;

        [[nodiscard]] std::expected<int, Error> upsert(
            Database& write_db, std::span<const Vector::Key> keys, std::span<const std::vector<float>> vectors) override;

        [[nodiscard]] std::expected<std::int64_t, Error> remove_owner(
            Database& write_db, std::string_view owner_kind, std::string_view owner_id) override;

        [[nodiscard]] std::expected<std::int64_t, Error> purge_model(
            Database& write_db,
            const std::vector<std::string>& models,
            std::string_view keep_model,
            std::optional<std::int64_t> expected_count = std::nullopt) override;

        // A candidate list ranks locally, by brute force over the list (as every
        // backend does). With no list: the remote's top-N for the query
        // (prefetched, or one query), plus the pending outbox rows, all rescored
        // locally. It is used when it settles the answer: at least k hits, the
        // k-th scoring above 0 (a row the remote does not hold scores 0), when the
        // page was full strictly above the page floor, and no tie among the first
        // k+1 (a tie is ordered by the main scan's row order). Otherwise the exact
        // main scan answers.
        [[nodiscard]] std::expected<std::vector<Vector::Hit>, Error> top_k(
            Database& db,
            std::string_view owner_kind,
            std::string_view representation,
            std::string_view model,
            std::span<const float> query,
            int k,
            std::span<const std::string> candidate_owner_ids,
            std::optional<std::int64_t> repo_id) override;

        [[nodiscard]] std::expected<Vector::PendingCounts, Error> count_pending(
            Database& db, std::string_view representation, std::string_view model) override;

        [[nodiscard]] std::expected<EmbeddingChunk, Error> collect_pending(
            Database& db,
            EmbedOwnerFamily family,
            std::string_view representation,
            std::string_view model,
            int max_rows,
            std::string_view after_owner_kind = {},
            std::string_view after_owner_id = {}) override;

        [[nodiscard]] std::expected<std::vector<Vector::ModelRows>, Error> list_models(Database& db) override;

    private:
        [[nodiscard]] std::expected<RemoteCandidates, Error> candidates_for(
            std::string_view owner_kind, std::string_view representation, std::string_view model, std::span<const float> query, int fetch) const;
        void note_fallback(std::string reason) const;

        RemoteVectorClient client_;
        RemoteVectorOptions options_;
        std::shared_ptr<const RemotePrefetch> prefetch_;
        MainDbVectorStore main_;
        mutable std::mutex mutex_;
        mutable std::string fallback_reason_;
        mutable int remote_answers_ = 0;
    };

    // The owner kinds a search scope ranks: what the search path prefetches.
    [[nodiscard]] std::vector<std::string_view> remote_owner_kinds_for_scope(SearchScope scope);
} // namespace kaarne::Storage
