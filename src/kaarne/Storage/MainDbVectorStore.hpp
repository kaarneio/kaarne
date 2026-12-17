// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

#include "kaarne/Vector/Store.hpp"

namespace kaarne::Storage
{
    // The one INSERT into `embedding` for a batch: Vector::Store::upsert's contract.
    // Lives in Embeddings.cpp with the rest of that table's token-bearing SQL.
    [[nodiscard]] std::expected<int, Error> write_embedding_rows(
        Database& write_db, std::span<const Vector::Key> keys, std::span<const std::vector<float>> vectors);

    // Backend 1 and the default: the `embedding` table of
    // the main database and brute-force Embedding::cosine. It works on any
    // connection it is handed and holds no state, so one instance serves every
    // thread. See Vector/Store.hpp for the contract and the locking rules.
    class MainDbVectorStore final : public Vector::Store
    {
    public:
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
    };
} // namespace kaarne::Storage
