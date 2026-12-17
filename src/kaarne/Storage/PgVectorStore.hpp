// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

#include "kaarne/Storage/MainDbVectorStore.hpp"
#include "kaarne/Vector/Store.hpp"

#include <cstdint>
#include <expected>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

// backend 2, pgvector, behind the
// Vector::Store seam. docs/vector-store-pgvector.md is the operator's note.
//
// THE SOURCE OF TRUTH STAYS `embedding`. Every write is MainDbVectorStore's
// write (the same rows, the same counts); on Postgres with the `vector`
// extension installed, a pg-only side table `kaarne_vector` (one row per
// embedding row: its key, dim and the vector as pgvector's type) is kept in
// step by a row trigger ON embedding, so every writer is mirrored in its own
// transaction -- the store's upsert, Embeddings.cpp's direct INSERT, the code
// index reset's DELETE, the purge. count_pending / collect_pending /
// list_models read `embedding` as before.
//
// LAZY DDL, NO SCHEMA STEP: prepare() creates the side table, its indexes,
// two functions and the trigger (IF NOT EXISTS / OR REPLACE) in a SAVEPOINT,
// then backfills the side table from `embedding`. A write calls it when the
// extension is installed and the table is not there yet. The store never runs
// CREATE EXTENSION (a database-wide, privileged act: the administrator's, or
// the test cluster fixture's). The extension is never needed for a write to
// succeed or for the daemon to start: without it everything is MainDb's.
//
// top_k: an exact ranking by `<=>` (cosine distance) on the side table, then
// rescored with Embedding::cosine on the stored blob, so the cosine values and
// the contract's order (ties in the backend's stable scan order, a zero or
// wrong-length vector scoring 0) are MainDbVectorStore's. With no candidate
// list and at least `ann_min_rows` rows in the side table, the per-dimension
// HNSW index answers instead (approximate, iterative_scan = strict_order,
// pgvector >= 0.8); fewer than k rows from it falls back to the exact query.
// A candidate list is ranked by brute force, exactly as MainDbVectorStore
// does: it is bounded by the list, an index buys nothing there.
//
// Every pgvector name is schema-qualified with the extension's own schema
// (from pg_extension): a Kaarne connection's search_path is its own schema only.
namespace kaarne::Storage
{
    struct PgVectorOptions
    {
        // The extension to look for. Tests name a missing one to prove the
        // unavailable path on a cluster that has pgvector.
        std::string extension = "vector";
        // Side-table rows (pg_class.reltuples) from which top_k uses the HNSW
        // index; 0 = always (tests). Below it the exact scan is cheap.
        std::int64_t ann_min_rows = 20000;
    };

    // What one probe of a database found. Read-only: one query.
    struct PgVectorState
    {
        bool postgres = false;
        bool extension_installed = false;
        std::string extension_schema;  // where its types and operators live
        std::string extension_version; // "0.8.7"
        std::string schema;            // current_schema(): the Kaarne schema
        bool table_exists = false;     // kaarne_vector exists in `schema`
        bool table_has_vector = false; // ... and still has its pgvec column (DROP EXTENSION ... CASCADE removes it)
        bool decoder_exists = false;   // kaarne_blob_vector(bytea) exists in `schema` (CASCADE removes it too)
        bool sync_exists = false;      // kaarne_vector_sync() (the trigger function) exists in `schema`
        bool table_ready = false;      // the mirror is complete: table, pgvec column and decoder (extension installed)
        // The extension is gone but this schema still has the mirror's trigger function or table:
        // the triggers ON embedding would fail every write until it is dropped.
        bool stale_mirror = false;
        double side_rows = -1;         // pg_class.reltuples of kaarne_vector (-1 = never analysed)
        std::string reason;            // why the backend is unavailable; empty when ready

        [[nodiscard]] bool ready() const
        {
            return postgres && extension_installed && table_ready;
        }
    };

    // Which backend Vector::default_store() uses for `db`, and why.
    struct VectorBackendChoice
    {
        std::string backend; // "main" | "pgvector" | "remote" (the search path's, RemoteVectorStore.hpp)
        std::string reason;
    };

    // Indexes are built for dimensions up to this (pgvector's HNSW limit for `vector`).
    inline constexpr int kPgVectorMaxIndexedDim = 2000;
    // Rows fetched past k before the exact rescore, so a float/double rounding
    // difference between `<=>` and Embedding::cosine cannot move a row across the cut.
    inline constexpr int kPgVectorRescoreMargin = 16;

    class PgVectorStore final : public Vector::Store
    {
    public:
        PgVectorStore() = default;
        explicit PgVectorStore(PgVectorOptions options);

        [[nodiscard]] const PgVectorOptions& options() const
        {
            return options_;
        }

        [[nodiscard]] std::expected<PgVectorState, Error> probe(Database& db) const;

        // Creates what this schema needs (see above) and backfills it; idempotent.
        // Runs on a write connection: inside the caller's transaction it is a
        // savepoint, so a failure here leaves the caller's work untouched.
        // Refused, with the probe's reason, when the extension is not installed.
        [[nodiscard]] std::expected<void, Error> prepare(Database& write_db) const;

        // top_k once probe() said ready (Vector::default_store()'s path).
        [[nodiscard]] std::expected<std::vector<Vector::Hit>, Error> top_k_ready(
            Database& db,
            const PgVectorState& state,
            std::string_view owner_kind,
            std::string_view representation,
            std::string_view model,
            std::span<const float> query,
            int k,
            std::span<const std::string> candidate_owner_ids,
            std::optional<std::int64_t> repo_id) const;

        // EXPLAIN of the statement the ANN path runs (ops, tests).
        [[nodiscard]] std::expected<std::string, Error> explain_ann(
            Database& db, std::string_view owner_kind, std::string_view representation, std::string_view model, std::span<const float> query, int k) const;

        [[nodiscard]] std::expected<int, Error> upsert(
            Database& write_db, std::span<const Vector::Key> keys, std::span<const std::vector<float>> vectors) override;

        [[nodiscard]] std::expected<std::int64_t, Error> remove_owner(
            Database& write_db, std::string_view owner_kind, std::string_view owner_id) override;

        [[nodiscard]] std::expected<std::int64_t, Error> purge_model(
            Database& write_db,
            const std::vector<std::string>& models,
            std::string_view keep_model,
            std::optional<std::int64_t> expected_count = std::nullopt) override;

        // Refused with the probe's reason when the backend is not ready
        // (search answers lexically and says semantic unavailable).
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
        // Before a write: build the side table when the extension is there and it is not;
        // drop the mirror's leftovers when the extension is gone (drop_stale_mirror).
        [[nodiscard]] std::expected<void, Error> prepare_if_needed(Database& write_db) const;

        // The extension was dropped (DROP EXTENSION ... CASCADE removes the decoder function and
        // the pgvec column, not the trigger function or the three triggers ON embedding): drop the
        // triggers, both functions and the side table, in a savepoint, so writes to `embedding`
        // work again. prepare() rebuilds all of it if the extension comes back.
        [[nodiscard]] std::expected<void, Error> drop_stale_mirror(Database& write_db, const PgVectorState& state) const;

        // remove_owner / purge_model write `embedding` too: repair first (best effort).
        void repair_if_stale(Database& write_db) const;

        PgVectorOptions options_;
        mutable MainDbVectorStore main_; // stateless; mutable only because its methods are not const
    };

    // Vector::default_store()'s decision for `db`: "pgvector" only on Postgres
    // with the extension installed and this schema's side table built; else
    // "main", with the named reason. One probe; nothing is created.
    // The no-store overload reads the instance's vector_store
    // setting first: "remote" when it is remote and resolve_remote_vector_store
    // finds it usable (the search tool and GET /api/search then rank with the
    // remote's candidates); otherwise the main-or-pgvector choice, its reason prefixed with
    // why the setting's backend is not in use.
    [[nodiscard]] VectorBackendChoice choose_vector_backend(Database& db, const PgVectorStore& pg);
    [[nodiscard]] VectorBackendChoice choose_vector_backend(Database& db);

    // The store Vector::default_store() returns: per call, SQLite -> MainDbVectorStore
    // (no SQL added); Postgres -> PgVectorStore's writes (which build the side table
    // lazily) and its top_k when ready, else MainDbVectorStore's.
    class SelectingVectorStore final : public Vector::Store
    {
    public:
        SelectingVectorStore() = default;
        explicit SelectingVectorStore(PgVectorOptions options);

        [[nodiscard]] const PgVectorStore& pgvector() const
        {
            return pg_;
        }

        [[nodiscard]] std::expected<int, Error> upsert(
            Database& write_db, std::span<const Vector::Key> keys, std::span<const std::vector<float>> vectors) override;

        [[nodiscard]] std::expected<std::int64_t, Error> remove_owner(
            Database& write_db, std::string_view owner_kind, std::string_view owner_id) override;

        [[nodiscard]] std::expected<std::int64_t, Error> purge_model(
            Database& write_db,
            const std::vector<std::string>& models,
            std::string_view keep_model,
            std::optional<std::int64_t> expected_count = std::nullopt) override;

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
        MainDbVectorStore main_;
        PgVectorStore pg_;
    };
} // namespace kaarne::Storage
