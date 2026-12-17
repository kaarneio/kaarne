// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Storage/FileContent.hpp"

#include "kaarne/Storage/PathNormalize.hpp"
#include "kaarne/Storage/Statement.hpp"

#include <algorithm>

namespace kaarne::Storage
{
    namespace
    {
        struct FileRow
        {
            std::int64_t file_id = 0;
            std::string path; // as stored
            std::string current_blob_id;
            std::string language;
            std::string indexed_at;
        };

        // (repo_id, path) -> the file row + its current state. Paths are
        // stored normalized, so the lookup normalizes the
        // caller's spelling the same way rather than demanding it match
        // byte-for-byte.
        [[nodiscard]] std::expected<std::optional<FileRow>, Error> find_file_row(
            Database& db, std::int64_t repo_id, std::string_view path)
        {
            auto stmt = Statement::create(
                db,
                "SELECT f.file_id, f.path, COALESCE(fs.blob_id, ''), COALESCE(fs.language, ''), COALESCE(fs.indexed_at, '') "
                "FROM file f LEFT JOIN file_state fs ON fs.file_id = f.file_id "
                "WHERE f.repo_id = ? AND f.path = ?");
            if (!stmt)
            {
                return std::unexpected(stmt.error());
            }
            if (auto r = stmt->bind(1, repo_id); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = stmt->bind(2, normalize_path(path)); !r)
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
                return std::optional<FileRow>{};
            }
            return std::optional<FileRow>{FileRow{
                .file_id = stmt->column_int64(0),
                .path = stmt->column_text(1),
                .current_blob_id = stmt->column_text(2),
                .language = stmt->column_text(3),
                .indexed_at = stmt->column_text(4),
            }};
        }

        // The reachability rule: current blob, a
        // file_blob_history row, or the symbol_occurrence derivation —
        // nothing else. One EXISTS query per source, cheapest first.
        [[nodiscard]] std::expected<bool, Error> blob_reachable_from_file(
            Database& db, const FileRow& file, std::string_view blob_id)
        {
            if (blob_id == file.current_blob_id && !file.current_blob_id.empty())
            {
                return true;
            }

            auto history = Statement::create(
                db, "SELECT 1 FROM file_blob_history WHERE file_id = ? AND blob_id = ?");
            if (!history)
            {
                return std::unexpected(history.error());
            }
            if (auto r = history->bind(1, file.file_id); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = history->bind(2, blob_id); !r)
            {
                return std::unexpected(r.error());
            }
            auto history_row = history->step();
            if (!history_row)
            {
                return std::unexpected(history_row.error());
            }
            if (*history_row)
            {
                return true;
            }

            // The derivation joins on the symbol table's own stored path —
            // same repo, same normalized text as file.path.
            auto derived = Statement::create(
                db,
                "SELECT 1 FROM symbol_occurrence so JOIN symbol s ON s.symbol_id = so.symbol_id "
                "WHERE s.repo_id = (SELECT repo_id FROM file WHERE file_id = ?) AND s.path = ? AND so.blob_id = ?");
            if (!derived)
            {
                return std::unexpected(derived.error());
            }
            if (auto r = derived->bind(1, file.file_id); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = derived->bind(2, file.path); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = derived->bind(3, blob_id); !r)
            {
                return std::unexpected(r.error());
            }
            auto derived_row = derived->step();
            if (!derived_row)
            {
                return std::unexpected(derived_row.error());
            }
            return *derived_row;
        }
    } // namespace

    std::expected<std::optional<FileContent>, Error> read_file_content(
        Database& db, std::int64_t repo_id, std::string_view path, std::optional<std::string_view> blob_id)
    {
        auto file = find_file_row(db, repo_id, path);
        if (!file)
        {
            return std::unexpected(file.error());
        }
        if (!*file)
        {
            return std::optional<FileContent>{};
        }

        std::string serve_blob = (*file)->current_blob_id;
        if (blob_id)
        {
            auto reachable = blob_reachable_from_file(db, **file, *blob_id);
            if (!reachable)
            {
                return std::unexpected(reachable.error());
            }
            if (!*reachable)
            {
                // Indistinguishable from an untracked path on purpose —
                // see the header: never "forbidden," never a probe.
                return std::optional<FileContent>{};
            }
            serve_blob = std::string(*blob_id);
        }
        if (serve_blob.empty())
        {
            // Tracked file with no indexed state yet — no content to serve.
            return std::optional<FileContent>{};
        }

        auto blob = Statement::create(db, "SELECT byte_len, content FROM blob WHERE blob_id = ?");
        if (!blob)
        {
            return std::unexpected(blob.error());
        }
        if (auto r = blob->bind(1, serve_blob); !r)
        {
            return std::unexpected(r.error());
        }
        auto blob_row = blob->step();
        if (!blob_row)
        {
            return std::unexpected(blob_row.error());
        }
        if (!*blob_row)
        {
            return std::optional<FileContent>{};
        }

        return std::optional<FileContent>{FileContent{
            .path = (*file)->path,
            .blob_id = serve_blob,
            .byte_len = blob->column_int64(0),
            .content_stored = !blob->column_is_null(1),
            .content = blob->column_blob(1),
            .language = (*file)->language,
            .indexed_at = (*file)->indexed_at,
        }};
    }

    std::expected<std::vector<FileSymbolSpan>, Error> file_symbol_spans(Database& db, std::int64_t repo_id, std::string_view path)
    {
        auto stmt = Statement::create(
            db,
            "SELECT sc.symbol_id, COALESCE(sc.name, ''), sc.kind, sc.start_byte, sc.end_byte, sc.start_line "
            "FROM symbol_current sc JOIN file f ON f.file_id = sc.file_id "
            "WHERE f.repo_id = ? AND f.path = ? ORDER BY sc.start_byte, sc.end_byte DESC");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = stmt->bind(1, repo_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = stmt->bind(2, normalize_path(path)); !r)
        {
            return std::unexpected(r.error());
        }
        std::vector<FileSymbolSpan> spans;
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
            spans.push_back(FileSymbolSpan{
                .symbol_id = stmt->column_text(0),
                .name = stmt->column_text(1),
                .kind = stmt->column_text(2),
                .start_byte = stmt->column_int64(3),
                .end_byte = stmt->column_int64(4),
                .start_line = stmt->column_int64(5),
            });
        }
        return spans;
    }

    std::expected<std::optional<FileHistory>, Error> file_history(Database& db, std::int64_t repo_id, std::string_view path)
    {
        auto file = find_file_row(db, repo_id, path);
        if (!file)
        {
            return std::unexpected(file.error());
        }
        if (!*file)
        {
            return std::optional<FileHistory>{};
        }

        FileHistory history{.path = (*file)->path, .current = (*file)->current_blob_id, .versions = {}};

        // One pass: history rows first (they win the dedup), then the
        // derivation's per-blob latest observation. GROUP BY in the
        // derived arm because one blob is observed by many symbols — the
        // version list wants each content exactly once, stamped with the
        // last time anything saw it.
        auto stmt = Statement::create(
            db,
            "SELECT h.blob_id, COALESCE(b.byte_len, 0), COALESCE(h.observed_at, ''), 'history' AS source "
            "FROM file_blob_history h LEFT JOIN blob b ON b.blob_id = h.blob_id WHERE h.file_id = ?1 "
            "UNION ALL "
            "SELECT so.blob_id, COALESCE(b.byte_len, 0), COALESCE(MAX(so.observed_at), ''), 'derived' "
            "FROM symbol_occurrence so JOIN symbol s ON s.symbol_id = so.symbol_id "
            "LEFT JOIN blob b ON b.blob_id = so.blob_id "
            "WHERE s.repo_id = ?2 AND s.path = ?3 GROUP BY so.blob_id, b.byte_len");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = stmt->bind(1, (*file)->file_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = stmt->bind(2, repo_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = stmt->bind(3, (*file)->path); !r)
        {
            return std::unexpected(r.error());
        }

        std::vector<FileVersion> versions;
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
            FileVersion version{
                .blob_id = stmt->column_text(0),
                .byte_len = stmt->column_int64(1),
                .observed_at = stmt->column_text(2),
                .source = stmt->column_text(3),
            };
            // Dedup by blob_id, history wins — history rows arrive first
            // (UNION ALL preserves arm order under no outer ORDER BY, but
            // don't lean on that: check explicitly).
            auto existing = std::find_if(versions.begin(), versions.end(), [&](const FileVersion& v) { return v.blob_id == version.blob_id; });
            if (existing != versions.end())
            {
                if (existing->source == "derived" && version.source == "history")
                {
                    *existing = std::move(version);
                }
                continue;
            }
            versions.push_back(std::move(version));
        }

        // Newest first; the current blob floats to the top on timestamp
        // ties (it's the one the file HAS).
        std::stable_sort(versions.begin(), versions.end(), [&](const FileVersion& a, const FileVersion& b) {
            if (a.observed_at != b.observed_at)
            {
                return a.observed_at > b.observed_at;
            }
            return (a.blob_id == history.current) > (b.blob_id == history.current);
        });
        history.versions = std::move(versions);
        return std::optional<FileHistory>{std::move(history)};
    }
} // namespace kaarne::Storage
