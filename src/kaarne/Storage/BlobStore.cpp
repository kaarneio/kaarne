// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Storage/BlobStore.hpp"

#include "kaarne/Storage/SymbolStore.hpp"
#include "kaarne/Storage/Statement.hpp"


namespace kaarne::Storage
{
    std::expected<void, Error> store_blob(Database& db, std::string_view blob_id, std::string_view content)
    {
        auto stmt = Statement::create(
            db,
            "INSERT INTO blob (blob_id, byte_len, content) VALUES (?, ?, ?) "
            "ON CONFLICT(blob_id) DO UPDATE SET content = excluded.content "
            "WHERE blob.content IS NULL AND excluded.content IS NOT NULL");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = stmt->bind(1, blob_id); !r)
        {
            return r;
        }
        if (auto r = stmt->bind(2, static_cast<std::int64_t>(content.size())); !r)
        {
            return r;
        }
        if (auto r = stmt->bind_blob(3, content); !r)
        {
            return r;
        }
        if (auto r = stmt->step(); !r)
        {
            return std::unexpected(r.error());
        }
        return {};
    }

    std::expected<std::vector<std::string>, Error> missing_blob_ids(Database& db, const std::vector<std::string>& blob_ids)
    {
        auto stmt = Statement::create(db, "SELECT 1 FROM blob WHERE blob_id = ? AND content IS NOT NULL");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }

        std::vector<std::string> missing;
        for (const auto& blob_id : blob_ids)
        {
            if (auto r = stmt->bind(1, blob_id); !r)
            {
                return std::unexpected(r.error());
            }
            auto row = stmt->step();
            if (!row)
            {
                return std::unexpected(row.error());
            }
            if (!*row)
            {
                missing.push_back(blob_id);
            }
            if (auto r = stmt->reset(); !r)
            {
                return std::unexpected(r.error());
            }
        }
        return missing;
    }

    std::expected<std::optional<std::string>, Error> read_blob(Database& db, std::string_view blob_id)
    {
        auto stmt = Statement::create(db, "SELECT content FROM blob WHERE blob_id = ?");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = stmt->bind(1, blob_id); !r)
        {
            return std::unexpected(r.error());
        }
        auto row = stmt->step();
        if (!row)
        {
            return std::unexpected(row.error());
        }
        if (!*row)
        {
            return std::nullopt;
        }
        if (stmt->column_is_null(0))
        {
            return std::nullopt; // row exists but its bytes are not stored (partial) — NOT an empty file
        }
        return stmt->column_blob(0);
    }

    std::expected<std::unordered_map<std::string, std::string>, Error> current_blob_ids(Database& db, std::string_view repo_root)
    {
        std::unordered_map<std::string, std::string> result;

        auto repo_id = find_repo_id(db, repo_root);
        if (!repo_id)
        {
            return std::unexpected(repo_id.error());
        }
        if (!*repo_id)
        {
            return result; // never indexed — nothing tracked, empty map
        }

        auto stmt = Statement::create(
            db,
            "SELECT f.path, fs.blob_id FROM file f "
            "JOIN file_state fs ON fs.file_id = f.file_id "
            "WHERE f.repo_id = ? AND fs.blob_id IS NOT NULL");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = stmt->bind(1, **repo_id); !r)
        {
            return std::unexpected(r.error());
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
            result.emplace(stmt->column_text(0), stmt->column_text(1));
        }
        return result;
    }

    std::expected<std::size_t, Error> reclaim_blob_content(Database& db, const std::vector<std::string>& blob_ids, std::vector<std::string>* cleared_ids)
    {
        if (blob_ids.empty())
        {
            return std::size_t{0};
        }

        auto transaction = Transaction::begin(db);
        if (!transaction)
        {
            return std::unexpected(transaction.error());
        }

        std::size_t reclaimed = 0;
        std::vector<std::string> cleared; // published only once the transaction commits
        for (const auto& blob_id : blob_ids)
        {
            // Guard: NULL the bytes only
            // when no file indexed at any depth other than 'declarations'
            // currently points at the blob, AND no such file's version trail
            // (file_blob_history — the version viewer reads those bytes)
            // references it. A file with no file_state row at all (forgotten)
            // contributes nothing to either NOT EXISTS.
            auto stmt = Statement::create(
                db,
                "UPDATE blob SET content = NULL "
                "WHERE blob_id = ?1 AND content IS NOT NULL "
                "AND NOT EXISTS (SELECT 1 FROM file_state fs WHERE fs.blob_id = ?1 "
                "                AND COALESCE(fs.analysis_mode, '') <> 'declarations') "
                "AND NOT EXISTS (SELECT 1 FROM file_blob_history h JOIN file_state fs ON fs.file_id = h.file_id "
                "                WHERE h.blob_id = ?1 AND COALESCE(fs.analysis_mode, '') <> 'declarations')");
            if (!stmt)
            {
                return std::unexpected(stmt.error());
            }
            if (auto r = stmt->bind(1, blob_id); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = stmt->step(); !r)
            {
                return std::unexpected(r.error());
            }
            const auto changed = static_cast<std::size_t>(db.changes());
            reclaimed += changed;
            if (changed > 0)
            {
                cleared.push_back(blob_id);
            }
        }

        if (auto r = transaction->commit(); !r)
        {
            return std::unexpected(r.error());
        }
        if (cleared_ids != nullptr)
        {
            cleared_ids->insert(cleared_ids->end(), cleared.begin(), cleared.end());
        }
        return reclaimed;
    }

    namespace
    {
        // The reclaim candidates of repo ?1, as a CTE both
        // find_reclaimable_blobs and summarize_reclaimable_blobs select from.
        // `needed` is reclaim_blob_content's two NOT EXISTS clauses turned
        // into one set (file_state has no blob_id index, so a per-candidate
        // correlated scan would be quadratic on a large index); a blob_id is
        // never NULL in either arm (file_blob_history.blob_id is NOT NULL,
        // the file_state arm filters NULL), so NOT IN is exact.
        constexpr const char* kReclaimCandidatesCte =
            "WITH decl_file(file_id, blob_id) AS ("
            "  SELECT fs.file_id, fs.blob_id FROM file f JOIN file_state fs ON fs.file_id = f.file_id "
            "  WHERE f.repo_id = ?1 AND fs.analysis_mode = 'declarations'"
            "), cand(blob_id) AS ("
            "  SELECT blob_id FROM decl_file WHERE blob_id IS NOT NULL "
            "  UNION SELECT h.blob_id FROM file_blob_history h JOIN decl_file d ON d.file_id = h.file_id"
            "), needed(blob_id) AS ("
            "  SELECT blob_id FROM file_state WHERE blob_id IS NOT NULL AND COALESCE(analysis_mode, '') <> 'declarations' "
            "  UNION SELECT h.blob_id FROM file_blob_history h JOIN file_state fs ON fs.file_id = h.file_id "
            "  WHERE COALESCE(fs.analysis_mode, '') <> 'declarations'"
            "), reclaimable(blob_id, byte_len) AS ("
            "  SELECT b.blob_id, b.byte_len FROM cand c JOIN blob b ON b.blob_id = c.blob_id "
            "  WHERE b.content IS NOT NULL AND c.blob_id NOT IN (SELECT blob_id FROM needed)"
            ") ";
    } // namespace

    std::expected<std::vector<ReclaimableBlob>, Error> find_reclaimable_blobs(Database& db, std::int64_t repo_id, std::int64_t limit)
    {
        if (limit <= 0)
        {
            return std::unexpected(Error{.code = 0, .message = "find_reclaimable_blobs: limit must be > 0"});
        }
        auto stmt = Statement::create(
            db, std::string(kReclaimCandidatesCte) + "SELECT blob_id, byte_len FROM reclaimable ORDER BY blob_id LIMIT ?2");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = stmt->bind(1, repo_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = stmt->bind(2, limit); !r)
        {
            return std::unexpected(r.error());
        }
        std::vector<ReclaimableBlob> found;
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
            found.push_back(ReclaimableBlob{.blob_id = stmt->column_text(0), .byte_len = stmt->column_int64(1)});
        }
        return found;
    }

    std::expected<ReclaimableSummary, Error> summarize_reclaimable_blobs(Database& db, std::int64_t repo_id)
    {
        auto stmt = Statement::create(
            db, std::string(kReclaimCandidatesCte) + "SELECT COUNT(*), COALESCE(SUM(byte_len), 0) FROM reclaimable");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = stmt->bind(1, repo_id); !r)
        {
            return std::unexpected(r.error());
        }
        auto row = stmt->step();
        if (!row)
        {
            return std::unexpected(row.error());
        }
        ReclaimableSummary summary;
        if (*row)
        {
            summary.count = stmt->column_int64(0);
            summary.bytes = stmt->column_int64(1);
        }
        return summary;
    }
} // namespace kaarne::Storage
