// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Storage/MainDbVectorStore.hpp"

#include "kaarne/Embedding/Vectors.hpp"
#include "kaarne/Storage/Statement.hpp"

#include <algorithm>
#include <cstddef>
#include <utility>

namespace kaarne::Storage
{
    namespace
    {
        using Corpus = std::vector<std::pair<std::string, std::vector<float>>>;

        // One statement holds this many candidate ids; well under every backend's bound-parameter limit.
        constexpr std::size_t kCandidateIdsPerStatement = 500;

        // Appends the vectors of one (owner_kind, representation, model) to
        // `corpus`, in the statement's own row order: the order that breaks ties.
        //
        // `repo_id` given: bounds the scan to owner_ids that actually belong to
        // that repo instead of the whole `embedding` table. The
        // subquery differs by `owner_kind` because "belongs to this repo" means
        // something different for a symbol (its file's repo, always exactly one,
        // NOT NULL) than for a memory or work row (repo_id is optional by design,
        // so NULL stays visible).
        //
        // `candidate_ids` non-empty: only those owners.
        [[nodiscard]] std::expected<void, Error> load_embeddings(
            Database& db,
            std::string_view owner_kind,
            std::string_view representation,
            std::string_view model,
            std::optional<std::int64_t> repo_id,
            std::span<const std::string> candidate_ids,
            Corpus& corpus)
        {
            std::string sql = "SELECT owner_id, vec FROM embedding WHERE owner_kind = ? AND representation = ? AND model = ?";
            bool binds_repo = false;
            if (repo_id)
            {
                if (owner_kind == "symbol")
                {
                    sql += " AND owner_id IN (SELECT symbol_id FROM symbol_current JOIN file ON file.file_id = symbol_current.file_id "
                           "WHERE file.repo_id = ?)";
                    binds_repo = true;
                }
                else if (owner_kind == "memory")
                {
                    sql += " AND owner_id IN (SELECT memory_id FROM memory WHERE repo_id = ? OR repo_id IS NULL)";
                    binds_repo = true;
                }
                else if (owner_kind == "plan")
                {
                    sql += " AND owner_id IN (SELECT plan_id FROM plan WHERE repo_id = ? OR repo_id IS NULL)";
                    binds_repo = true;
                }
                else if (owner_kind == "task")
                {
                    sql += " AND owner_id IN (SELECT task_id FROM task WHERE repo_id = ? OR repo_id IS NULL)";
                    binds_repo = true;
                }
            }
            if (!candidate_ids.empty())
            {
                sql += " AND owner_id IN (?";
                for (std::size_t i = 1; i < candidate_ids.size(); ++i)
                {
                    sql += ", ?";
                }
                sql += ")";
            }

            auto stmt = Statement::create(db, sql);
            if (!stmt)
            {
                return std::unexpected(stmt.error());
            }
            if (auto r = stmt->bind(1, owner_kind); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = stmt->bind(2, representation); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = stmt->bind(3, model); !r)
            {
                return std::unexpected(r.error());
            }
            int next_bind = 4;
            if (binds_repo)
            {
                if (auto r = stmt->bind(next_bind++, *repo_id); !r)
                {
                    return std::unexpected(r.error());
                }
            }
            for (const auto& id : candidate_ids)
            {
                if (auto r = stmt->bind(next_bind++, id); !r)
                {
                    return std::unexpected(r.error());
                }
            }

            while (true)
            {
                auto row = stmt->step();
                if (!row)
                {
                    return std::unexpected(row.error());
                }
                if (!*row)
                {
                    break;
                }
                corpus.emplace_back(stmt->column_text(0), Embedding::blob_to_vector(stmt->column_blob(1)));
            }
            return {};
        }
    } // namespace

    std::expected<int, Error> MainDbVectorStore::upsert(
        Database& write_db, std::span<const Vector::Key> keys, std::span<const std::vector<float>> vectors)
    {
        return write_embedding_rows(write_db, keys, vectors);
    }

    std::expected<std::int64_t, Error> MainDbVectorStore::remove_owner(Database& write_db, std::string_view owner_kind, std::string_view owner_id)
    {
        auto stmt = Statement::create(write_db, "DELETE FROM embedding WHERE owner_kind = ? AND owner_id = ?");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = stmt->bind(1, owner_kind); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = stmt->bind(2, owner_id); !r)
        {
            return std::unexpected(r.error());
        }
        auto row = stmt->step();
        if (!row)
        {
            return std::unexpected(row.error());
        }
        return static_cast<std::int64_t>(write_db.changes());
    }

    std::expected<std::int64_t, Error> MainDbVectorStore::purge_model(
        Database& write_db, const std::vector<std::string>& models, std::string_view keep_model, std::optional<std::int64_t> expected_count)
    {
        return purge_embeddings_for_models(write_db, models, keep_model, expected_count);
    }

    std::expected<std::vector<Vector::Hit>, Error> MainDbVectorStore::top_k(
        Database& db,
        std::string_view owner_kind,
        std::string_view representation,
        std::string_view model,
        std::span<const float> query,
        int k,
        std::span<const std::string> candidate_owner_ids,
        std::optional<std::int64_t> repo_id)
    {
        if (k <= 0)
        {
            return std::vector<Vector::Hit>{};
        }

        Corpus corpus;
        if (candidate_owner_ids.empty())
        {
            if (auto loaded = load_embeddings(db, owner_kind, representation, model, repo_id, {}, corpus); !loaded)
            {
                return std::unexpected(loaded.error());
            }
        }
        else
        {
            for (std::size_t at = 0; at < candidate_owner_ids.size(); at += kCandidateIdsPerStatement)
            {
                const auto batch = candidate_owner_ids.subspan(at, std::min(kCandidateIdsPerStatement, candidate_owner_ids.size() - at));
                if (auto loaded = load_embeddings(db, owner_kind, representation, model, repo_id, batch, corpus); !loaded)
                {
                    return std::unexpected(loaded.error());
                }
            }
        }

        const auto top = Embedding::top_k(query, corpus, static_cast<std::size_t>(k));
        std::vector<Vector::Hit> hits;
        hits.reserve(top.size());
        for (const auto& hit : top)
        {
            hits.push_back(Vector::Hit{.owner_id = hit.owner_id, .cosine = hit.score});
        }
        return hits;
    }

    std::expected<Vector::PendingCounts, Error> MainDbVectorStore::count_pending(Database& db, std::string_view representation, std::string_view model)
    {
        return count_pending_embeddings(db, representation, model);
    }

    std::expected<EmbeddingChunk, Error> MainDbVectorStore::collect_pending(
        Database& db,
        EmbedOwnerFamily family,
        std::string_view representation,
        std::string_view model,
        int max_rows,
        std::string_view after_owner_kind,
        std::string_view after_owner_id)
    {
        return collect_pending_embedding_chunk(db, family, representation, model, max_rows, after_owner_kind, after_owner_id);
    }

    std::expected<std::vector<Vector::ModelRows>, Error> MainDbVectorStore::list_models(Database& db)
    {
        return list_embedding_models(db);
    }
} // namespace kaarne::Storage

// Vector::default_store() lives in PgVectorStore.cpp: the selecting store,
// which is this backend on SQLite and on a Postgres without pgvector.
