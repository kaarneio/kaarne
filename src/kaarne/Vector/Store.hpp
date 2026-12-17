// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

#include "kaarne/Error.hpp"
#include "kaarne/Hash.hpp"
#include "kaarne/Storage/Database.hpp"
#include "kaarne/Storage/Embeddings.hpp"

#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

// Where
// vectors live and how they are ranked, behind one interface. Search.cpp and
// the embed backfill job go through it and never name a backend. The default
// backend is Storage::MainDbVectorStore (the `embedding` table of the main
// database, brute-force cosine); pgvector or a hosted vector service plug in
// here later without touching search. Rulings: one index and one model per
// instance, old-model vectors purged after a backfill, lexical
// fallback when the store or the provider is unavailable.
//
// Every method takes the connection of the context it runs in, and takes no
// lock and submits no job of its own. So each path keeps its own discipline:
//   - a READ (top_k, count_pending, collect_pending, list_models) runs on the
//     caller's connection under the caller's lock;
//   - a WRITE (upsert, remove_owner, purge_model) runs INSIDE the caller's
//     WriteQueue job, on that job's connection, so a delete can share one
//     transaction with the row it belongs to.
//     A backend that reaches the network must not do so here: it records the
//     change in the transaction it was handed and sends it later.
// Code outside dispatch_mutex_ (under UnlockForSlowIo) must not call a READ with
// db(): the same rule applies to these methods as to any other DB call.
// The owners themselves (symbols, memories, work rows) always live in the main
// database, which is why a backend that keeps no vector there still gets a
// connection.
namespace kaarne::Vector
{
    struct Key
    {
        std::string owner_kind; // symbol | memory | plan | task
        std::string owner_id;
        std::string representation;
        std::string model;
        // SHA-256 of the embedded text. Stored beside the vector, never part of its identity.
        std::string source_hash;
    };

    struct Hit
    {
        std::string owner_id;
        float cosine{};
    };

    using PendingCounts = Storage::PendingEmbeddingCounts;
    using ModelRows = Storage::EmbeddingModelRows;

    class Store
    {
    public:
        virtual ~Store() = default;

        // All of them or none. An existing row for a Key is KEPT, not replaced,
        // and does not count: a writer that got there first wins. Refuses, writing
        // nothing, when the two spans differ in length or a vector is empty.
        // Returns the number of rows inserted.
        [[nodiscard]] virtual std::expected<int, Error> upsert(
            Storage::Database& write_db, std::span<const Key> keys, std::span<const std::vector<float>> vectors) = 0;

        // Every vector of one owner, any representation or model. Returns the number removed.
        // A path that removes an owner's row calls this in the row's own transaction, so
        // a vector never outlives its row. Today those are
        // MemoryRetention's purge and, for a symbol gone from symbol_current, index_file
        // and forget_deleted_file. Nothing deletes a plan or task row yet; the first path
        // that does joins this list (tests/vector_store_test.cpp fails until it does).
        [[nodiscard]] virtual std::expected<std::int64_t, Error> remove_owner(
            Storage::Database& write_db, std::string_view owner_kind, std::string_view owner_id) = 0;

        // Removes every vector of `models` as one unit, never one of
        // `keep_model` (naming it is refused). `expected_count`, when given, is
        // checked at the moment of deletion and a mismatch removes nothing.
        // Returns the number removed.
        [[nodiscard]] virtual std::expected<std::int64_t, Error> purge_model(
            Storage::Database& write_db,
            const std::vector<std::string>& models,
            std::string_view keep_model,
            std::optional<std::int64_t> expected_count = std::nullopt) = 0;

        // The `k` best vectors of (owner_kind, representation, model) by cosine
        // against `query`, best first; a vector of another length, or a zero one,
        // scores 0. Equal scores keep the backend's own scan order, which must be
        // stable for one set of rows.
        //
        // `candidate_owner_ids` (unique ids) restricts the ranking to those owners
        // and EMPTY MEANS ALL: a caller holding an empty id list must not call.
        // This is how a lexical hit outside the top-K still gets its accurate
        // cosine. `repo_id` keeps only owners of that repo, plus memories and
        // work rows that belong to no repo. Both restrictions apply together.
        [[nodiscard]] virtual std::expected<std::vector<Hit>, Error> top_k(
            Storage::Database& db,
            std::string_view owner_kind,
            std::string_view representation,
            std::string_view model,
            std::span<const float> query,
            int k,
            std::span<const std::string> candidate_owner_ids,
            std::optional<std::int64_t> repo_id) = 0;

        // Owners with no vector for (representation, model).
        [[nodiscard]] virtual std::expected<PendingCounts, Error> count_pending(
            Storage::Database& db, std::string_view representation, std::string_view model) = 0;

        // One bounded batch of those owners with the text to embed, after a keyset
        // cursor: Storage::collect_pending_embedding_chunk's contract.
        [[nodiscard]] virtual std::expected<Storage::EmbeddingChunk, Error> collect_pending(
            Storage::Database& db,
            Storage::EmbedOwnerFamily family,
            std::string_view representation,
            std::string_view model,
            int max_rows,
            std::string_view after_owner_kind = {},
            std::string_view after_owner_id = {}) = 0;

        // One row per (model, representation, owner_kind), ordered by those.
        [[nodiscard]] virtual std::expected<std::vector<ModelRows>, Error> list_models(Storage::Database& db) = 0;
    };

    // The Keys of a collected chunk, parallel to its texts.
    [[nodiscard]] inline std::vector<Key> keys_for_chunk(const Storage::EmbeddingChunk& chunk, std::string_view representation, std::string_view model)
    {
        std::vector<Key> keys;
        keys.reserve(chunk.size());
        for (std::size_t i = 0; i < chunk.size(); ++i)
        {
            keys.push_back(Key{
                .owner_kind = chunk.owner_kinds[i],
                .owner_id = chunk.owner_ids[i],
                .representation = std::string(representation),
                .model = std::string(model),
                .source_hash = kaarne::sha256_hex(chunk.texts[i]),
            });
        }
        return keys;
    }

    // The process's one store, constructed once: what a caller that was handed no
    // store uses. Storage::SelectingVectorStore, which picks per
    // call by the connection it is handed -- the main-database backend on SQLite and
    // on a Postgres without the `vector` extension; pgvector's ranking on a Postgres
    // with it (Storage/PgVectorStore.hpp; Storage::choose_vector_backend says which
    // and why). Every write and every pending/model read stays the main backend's.
    // This store never reaches the network, so it never ranks
    // with a remote backend: under vector_store=remote, the search tool and
    // GET /api/search fetch the remote's candidates with no lock held and pass a
    // Storage::RemoteVectorStore holding them (Storage/RemoteVectorStore.hpp);
    // every other caller ranks on the main database, which still holds every
    // vector. The writes reach the remote through the outbox triggers.
    [[nodiscard]] Store& default_store();
} // namespace kaarne::Vector
